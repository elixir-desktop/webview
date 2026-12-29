#include "host_controller.hpp"

#include "beam_cli.hpp"
#include "json_util.hpp"

#ifdef EDW_GTK3
#include <webkit2/webkit2.h>
#else
#include <webkit/webkit.h>
#endif

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <clocale>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace {

std::string join_path(const std::string& a, const std::string& b) {
  if (a.empty()) return b;
  if (a.back() == '/') return a + b;
  return a + "/" + b;
}

bool is_absolute(const std::string& p) { return !p.empty() && p[0] == '/'; }

std::vector<uint8_t> base64_decode(const std::string& in) {
  gsize len = 0;
  guchar* data = g_base64_decode(in.c_str(), &len);
  std::vector<uint8_t> out;
  if (data) {
    out.assign(data, data + len);
    g_free(data);
  }
  return out;
}

JsonObject* params_obj(JsonNode* params) {
  if (!params) return nullptr;
  return jsonutil::as_object(params);
}

bool is_host_runtime_env_key(const std::string& key) {
  static const char* const kStripped[] = {
      "LD_PRELOAD",
      "LD_LIBRARY_PATH",
      "DESKTOP_LD_PRELOAD",
      "REDIRECTIONS",
      "GIO_MODULE_DIR",
      "GDK_PIXBUF_MODULE_FILE",
      "GTK_IM_MODULE_FILE",
      "GST_PLUGIN_PATH",
      "GST_PLUGIN_SYSTEM_PATH",
      "GST_REGISTRY",
      "GDK_BACKEND",
  };
  for (const char* k : kStripped) {
    if (key == k) return true;
  }
  return false;
}

std::map<std::string, std::string> sanitized_base_env() {
  std::map<std::string, std::string> env;
  for (char** e = environ; e && *e; ++e) {
    std::string entry(*e);
    auto eq = entry.find('=');
    if (eq == std::string::npos) continue;
    std::string key = entry.substr(0, eq);
    if (!is_host_runtime_env_key(key)) {
      env[key] = entry.substr(eq + 1);
    }
  }
  return env;
}

bool attr_truthy(JsonObject* attrs, const char* key) {
  if (!attrs) return false;
  auto v = jsonutil::object_get_string(attrs, key);
  if (!v) return false;
  std::string lower = *v;
  for (auto& c : lower) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
  return lower == "true" || lower == key;
}

GdkPixbuf* pixbuf_from_png_bytes(const std::vector<uint8_t>& png) {
  if (png.empty()) return nullptr;
  GdkPixbufLoader* loader = gdk_pixbuf_loader_new();
  if (!loader) return nullptr;
  GError* err = nullptr;
  if (!gdk_pixbuf_loader_write(loader, png.data(), png.size(), &err)) {
    if (err) g_error_free(err);
    gdk_pixbuf_loader_close(loader, nullptr);
    g_object_unref(loader);
    return nullptr;
  }
  if (!gdk_pixbuf_loader_close(loader, &err)) {
    if (err) g_error_free(err);
    g_object_unref(loader);
    return nullptr;
  }
  GdkPixbuf* pb = gdk_pixbuf_loader_get_pixbuf(loader);
  if (pb) g_object_ref(pb);
  g_object_unref(loader);
  return pb;
}

void cleanup_notification_entry(NotificationEntry& entry, bool close_banner = true) {
  if (entry.handle) {
    if (entry.closed_handler != 0) {
      g_signal_handler_disconnect(entry.handle, entry.closed_handler);
      entry.closed_handler = 0;
    }
    if (close_banner) {
      GError* err = nullptr;
      notify_notification_close(entry.handle, &err);
      if (err) g_error_free(err);
    }
    g_object_unref(entry.handle);
    entry.handle = nullptr;
  }
}

bool looks_like_scheme(const std::string& s) {
  auto colon = s.find(':');
  if (colon == std::string::npos || colon == 0) return false;
  if (colon == 1 && s.size() >= 3 && (s[2] == '\\' || s[2] == '/')) return false;
  for (size_t i = 0; i < colon; i++) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    bool ok = (i == 0) ? std::isalpha(c) : (std::isalnum(c) || c == '+' || c == '.' || c == '-');
    if (!ok) return false;
  }
  return true;
}

void notify_object(RpcServer& server, const std::string& method, JsonObject* o) {
  JsonNode* n = json_node_alloc();
  json_node_init_object(n, o);
  json_object_unref(o);
  server.notify(method, n);
}

}  // namespace

HostController::HostController(HostConfig config) : config_(std::move(config)) {}

HostController::~HostController() {
  quit_initiated_ = true;
  restart_requested_ = false;
  stop_liveness_timer();
  stop_restart_kill_timer();
  stop_disconnect_watchdog();
  if (restart_timer_id_ != 0) {
    g_source_remove(restart_timer_id_);
    restart_timer_id_ = 0;
  }
  terminate_beam_tree(false);
  for (auto& [_, note] : notifications_) {
    if (note) cleanup_notification_entry(*note);
  }
  notifications_.clear();
  trays_.clear();
  for (auto& [_, icon] : icons_) {
    if (icon.pixbuf) g_object_unref(icon.pixbuf);
  }
  icons_.clear();
  for (auto& [_, e] : menus_) {
    if (e.menu) g_object_unref(e.menu);
    if (e.action_group) g_object_unref(e.action_group);
  }
  menus_.clear();
  windows_.clear();
}

bool HostController::start() {
  notify_init(config_.resolved_app_id().c_str());

  // WebKitGTK sandboxes the network/web process. Paths must be allowlisted
  // BEFORE any subprocess is spawned (creating/loading a WebView). Broad
  // roots like "/" are rejected by WebKit; allow the process cwd and the
  // host binary directory (packaged resources / local fixtures).
  {
    WebKitWebContext* ctx = webkit_web_context_get_default();
    gchar* cwd = g_get_current_dir();
    if (cwd) {
      webkit_web_context_add_path_to_sandbox(ctx, cwd, TRUE);
      g_free(cwd);
    }
    auto root = config_.resources_root();
    if (!root.empty()) webkit_web_context_add_path_to_sandbox(ctx, root.c_str(), TRUE);
  }

  server_.set_request_handler([this](JsonNode* id, const std::string& method, JsonNode* params,
                                     RpcServer::ReplyFn reply) {
    // Marshal onto GTK main thread
    struct Ctx {
      HostController* self;
      JsonNode* id;
      std::string method;
      JsonNode* params;
      RpcServer::ReplyFn reply;
    };
    auto* ctx = new Ctx{this, id, method, params, std::move(reply)};
    g_idle_add(
        +[](gpointer data) -> gboolean {
          auto* ctx = static_cast<Ctx*>(data);
          ctx->self->handle_request(ctx->id, ctx->method, ctx->params, ctx->reply);
          // id/params ownership transferred into handle_request free paths
          delete ctx;
          return G_SOURCE_REMOVE;
        },
        ctx);
  });

  server_.set_disconnect_handler([this]() {
    g_idle_add(
        +[](gpointer data) -> gboolean {
          static_cast<HostController*>(data)->client_disconnected();
          return G_SOURCE_REMOVE;
        },
        this);
  });
  server_.set_session_end_handler([this]() {
    g_idle_add(
        +[](gpointer data) -> gboolean {
          static_cast<HostController*>(data)->reset_session();
          return G_SOURCE_REMOVE;
        },
        this);
  });

  if (!server_.start(config_.host, config_.port)) return false;

  if (config_.beam_enabled && !config_.no_beam) {
    spawn_beam(true);
  }
  return true;
}

void HostController::client_disconnected() {
  bool was_initialized = initialized_;
  reset_session();
  // BEAM-first/dev (`--edw-no-beam`): exit with the Elixir client.
  if (config_.lifetime == Lifetime::Coupled || config_.no_beam) {
    quit_initiated_ = true;
    stop_restart_kill_timer();
    stop_disconnect_watchdog();
    terminate_beam_tree(false);
    exit(0);
  }
  if (was_initialized && !quit_initiated_ && !clean_exit_expected() && !restart_requested_ &&
      config_.restart_beam && beam_child_alive()) {
    stop_disconnect_watchdog();
    disconnect_watchdog_timer_id_ = g_timeout_add(
        kDisconnectWatchdogMs,
        +[](gpointer user_data) -> gboolean {
          auto* self = static_cast<HostController*>(user_data);
          self->disconnect_watchdog_timer_id_ = 0;
          if (!self->initialized_ && !self->quit_initiated_ && !self->clean_exit_expected() &&
              self->config_.restart_beam && self->beam_child_alive()) {
            fprintf(stderr, "edw: BEAM disconnected and did not exit or reconnect; forcing restart\n");
            self->force_restart_beam();
          }
          return G_SOURCE_REMOVE;
        },
        this);
  }
}

void HostController::terminate_beam_tree(bool force) {
  if (beam_watch_id_ != 0) {
    g_source_remove(beam_watch_id_);
    beam_watch_id_ = 0;
  }
  if (beam_pid_ > 0) {
    int sig = force ? SIGKILL : SIGTERM;
    // Negative pid targets the entire process group created via setpgid(0, 0).
    if (kill(-beam_pid_, sig) != 0) {
      kill(beam_pid_, sig);
    }
    int status = 0;
    if (force) {
      while (waitpid(beam_pid_, &status, 0) < 0 && errno == EINTR) {}
    } else {
      waitpid(beam_pid_, &status, WNOHANG);
    }
    beam_pid_ = 0;
  }
}

void HostController::stop_restart_kill_timer() {
  if (restart_kill_timer_id_ == 0) return;
  g_source_remove(restart_kill_timer_id_);
  restart_kill_timer_id_ = 0;
}

void HostController::stop_disconnect_watchdog() {
  if (disconnect_watchdog_timer_id_ == 0) return;
  g_source_remove(disconnect_watchdog_timer_id_);
  disconnect_watchdog_timer_id_ = 0;
}

void HostController::force_restart_beam() {
  stop_restart_kill_timer();
  stop_disconnect_watchdog();
  stop_liveness_timer();
  if (restart_timer_id_ != 0) {
    g_source_remove(restart_timer_id_);
    restart_timer_id_ = 0;
  }
  restart_requested_ = false;
  quit_initiated_ = false;
  expected_beam_exit_until_us_ = 0;
  terminate_beam_tree(true);
  reset_session();
  if (!config_.beam_enabled || config_.no_beam) return;
  spawn_beam(false);
}

void HostController::reset_session() {
  for (auto& [_, note] : notifications_) {
    if (note) cleanup_notification_entry(*note);
  }
  notifications_.clear();
  trays_.clear();
  windows_.clear();
  webviews_.clear();
  for (auto& [_, e] : menus_) {
    if (e.menu) g_object_unref(e.menu);
    if (e.action_group) g_object_unref(e.action_group);
  }
  menus_.clear();
  for (auto& [_, icon] : icons_) {
    if (icon.pixbuf) g_object_unref(icon.pixbuf);
  }
  icons_.clear();
  permission_policy_.clear();
  initialized_ = false;
}

std::string HostController::next_id(const std::string& prefix) {
  id_counter_++;
  return prefix + std::to_string(id_counter_);
}

void HostController::spawn_beam(bool pass_launch_args) {
  auto root = config_.resources_root();
  std::string beam_dir =
      config_.beam_path
          ? (is_absolute(*config_.beam_path) ? *config_.beam_path : join_path(root, *config_.beam_path))
          : join_path(root, "beam");
  std::string app_name = config_.beam_app.value_or("");
  if (app_name.empty()) {
    // first script in bin/
    GDir* dir = g_dir_open(join_path(beam_dir, "bin").c_str(), 0, nullptr);
    if (dir) {
      const gchar* name;
      while ((name = g_dir_read_name(dir))) {
        if (name[0] == '.') continue;
        std::string n = name;
        if (n.size() >= 4 && (n.substr(n.size() - 4) == ".bat" || n.substr(n.size() - 4) == ".cmd"))
          continue;
        app_name = n;
        break;
      }
      g_dir_close(dir);
    }
  }
  if (app_name.empty()) {
    fprintf(stderr, "edw: no beam app_name and no bin script found in %s\n", beam_dir.c_str());
    return;
  }
  std::string script = join_path(join_path(beam_dir, "bin"), app_name);
  std::string wd =
      config_.beam_working_dir
          ? (is_absolute(*config_.beam_working_dir) ? *config_.beam_working_dir
                                                    : join_path(root, *config_.beam_working_dir))
          : beam_dir;

  std::vector<std::string> argv_store;
  argv_store.push_back(script);
  for (auto& a : config_.beam_args) argv_store.push_back(a);
  if (pass_launch_args) {
    for (auto& a : config_.forwarded_argv) argv_store.push_back(a);
  }
  std::vector<char*> argv;
  for (auto& s : argv_store) argv.push_back(s.data());
  argv.push_back(nullptr);

  auto env_map = sanitized_base_env();
  for (int i = 1; i <= 4; i++) env_map.erase("EDW_ARG_" + std::to_string(i));
  if (pass_launch_args) {
    for (size_t i = 0; i < config_.forwarded_argv.size() && i < 4; i++) {
      env_map["EDW_ARG_" + std::to_string(i + 1)] = config_.forwarded_argv[i];
    }
  }
  env_map["EDW_PORT"] = std::to_string(server_.port());
  env_map["EDW_HOST"] = config_.host;
  for (auto& [k, v] : config_.extra_env) env_map[k] = v;
  if (env_map.find("RELEASE_DISTRIBUTION") == env_map.end()) {
    env_map["RELEASE_DISTRIBUTION"] = "none";
  }

  std::vector<std::string> env_store;
  env_store.reserve(env_map.size());
  for (auto& [k, v] : env_map) env_store.push_back(k + "=" + v);
  std::vector<char*> envp;
  for (auto& s : env_store) envp.push_back(s.data());
  envp.push_back(nullptr);

  GError* err = nullptr;
  // DO_NOT_REAP_CHILD is required so g_child_watch_add can observe the exit.
  // setpgid(0, 0) puts BEAM and its port children in one process group so
  // terminate_beam_tree() can clean up the entire subtree atomically.
  auto spawn_flags =
      static_cast<GSpawnFlags>(G_SPAWN_DEFAULT | G_SPAWN_DO_NOT_REAP_CHILD);
  if (!g_spawn_async(
          wd.c_str(), argv.data(), envp.data(), spawn_flags,
          +[](gpointer) -> void { setpgid(0, 0); }, nullptr, &beam_pid_, &err)) {
    fprintf(stderr, "edw: failed to spawn beam: %s\n", err ? err->message : "unknown");
    if (err) g_error_free(err);
    beam_pid_ = 0;
    return;
  }
  // Watch the child; when BEAM exits, decide whether to respawn it.
  if (beam_watch_id_ != 0) {
    g_source_remove(beam_watch_id_);
    beam_watch_id_ = 0;
  }
  beam_watch_id_ = g_child_watch_add(
      beam_pid_,
      +[](GPid pid, gint /*status*/, gpointer user_data) -> void {
        auto* self = static_cast<HostController*>(user_data);
        self->beam_watch_id_ = 0;
        // Ignore stale watches after activate respawn replaced the child.
        if (self->beam_pid_ != pid) return;
        self->beam_did_exit();
      },
      this);
  start_liveness_timer();
}

bool HostController::beam_child_alive() const {
  if (beam_pid_ <= 0) return false;
  // Ask the kernel whether the child can be reaped, without reaping it
  // (WNOWAIT keeps it for the GLib child watch / beam_did_exit). Do not use
  // the /proc state: a halting BEAM shows `Z` there as soon as its main
  // thread exits, while other threads still run and waitpid cannot reap it.
  // Treating that as dead dropped the child watch and leaked a zombie.
  siginfo_t info{};
  if (waitid(P_PID, static_cast<id_t>(beam_pid_), &info, WEXITED | WNOHANG | WNOWAIT) != 0) {
    return false;  // ECHILD: already reaped.
  }
  return info.si_pid == 0;
}

bool HostController::clean_exit_expected() const {
  return expected_beam_exit_until_us_ != 0 &&
         g_get_monotonic_time() <= expected_beam_exit_until_us_;
}

void HostController::mark_prepare_quit_window() {
  expected_beam_exit_until_us_ = g_get_monotonic_time() + kPrepareQuitWindowUs;
}

void HostController::exit_host_clean() {
  stop_liveness_timer();
  stop_restart_kill_timer();
  stop_disconnect_watchdog();
  if (restart_timer_id_ != 0) {
    g_source_remove(restart_timer_id_);
    restart_timer_id_ = 0;
  }
  exit(0);
}

void HostController::start_liveness_timer() {
  if (liveness_timer_id_ != 0) return;
  liveness_timer_id_ = g_timeout_add(
      kLivenessIntervalMs,
      +[](gpointer user_data) -> gboolean {
        auto* self = static_cast<HostController*>(user_data);
        self->check_beam_liveness();
        return G_SOURCE_CONTINUE;
      },
      this);
}

void HostController::stop_liveness_timer() {
  if (liveness_timer_id_ == 0) return;
  g_source_remove(liveness_timer_id_);
  liveness_timer_id_ = 0;
}

void HostController::check_beam_liveness() {
  // prepare_quit arms quit_initiated_ with a time window; if BEAM stays up
  // past the window, clear it so a later crash can still respawn.
  if (quit_initiated_ && !clean_exit_expected() && beam_child_alive()) {
    quit_initiated_ = false;
    expected_beam_exit_until_us_ = 0;
  }
  if (beam_pid_ <= 0) return;
  if (!beam_child_alive()) {
    beam_did_exit();
  }
}

void HostController::maybe_respawn_beam_for_activate() {
  if (quit_initiated_ || clean_exit_expected()) return;
  if (!config_.restart_beam || config_.no_beam || !config_.beam_enabled) return;
  if (beam_child_alive()) return;
  if (restart_timer_id_ != 0) {
    g_source_remove(restart_timer_id_);
    restart_timer_id_ = 0;
  }
  if (beam_pid_ > 0) {
    beam_did_exit();
    if (restart_timer_id_ != 0) {
      g_source_remove(restart_timer_id_);
      restart_timer_id_ = 0;
    }
  }
  if (beam_pid_ <= 0) {
    spawn_beam(false);
  }
}

void HostController::beam_did_exit() {
  if (beam_pid_ <= 0) return;
  // Activate respawn can reclaim a dead child and spawn a replacement before a
  // previously queued child-watch callback runs. Ignore that stale exit.
  if (beam_child_alive()) return;
  bool was_initialized = initialized_;
  bool clean = quit_initiated_ || clean_exit_expected();
  bool intentional_restart = restart_requested_;
  restart_requested_ = false;
  expected_beam_exit_until_us_ = 0;
  stop_liveness_timer();
  stop_restart_kill_timer();
  stop_disconnect_watchdog();
  if (beam_watch_id_ != 0) {
    g_source_remove(beam_watch_id_);
    beam_watch_id_ = 0;
    // Cancelling the watch leaves the child unreaped; reap so the pid can be
    // reused safely by the next spawn.
    int status = 0;
    waitpid(beam_pid_, &status, WNOHANG);
  }
  // Clean up any lingering grandchildren in the BEAM process group.
  if (beam_pid_ > 0) {
    kill(-beam_pid_, SIGKILL);
  }
  beam_pid_ = 0;
  reset_session();
  if (restart_timer_id_ != 0) {
    g_source_remove(restart_timer_id_);
    restart_timer_id_ = 0;
  }
  if (clean) {
    exit_host_clean();
    return;
  }
  if (intentional_restart) {
    if (!config_.beam_enabled || config_.no_beam) return;
    spawn_beam(false);
    return;
  }
  if (!config_.restart_beam) return;
  if (!was_initialized) {
    startup_failures_ += 1;
    if (config_.recovery_after > 0 && startup_failures_ >= config_.recovery_after &&
        config_.recovery_script) {
      fprintf(stderr, "edw: startup crash limit reached; running recovery script\n");
      beamcli::run_recover(config_);
      startup_failures_ = 0;
    }
  }
  beam_restart_attempts_ += 1;
  if (config_.restart_max_attempts > 0 &&
      beam_restart_attempts_ >= config_.restart_max_attempts) {
    fprintf(stderr, "edw: beam exited; restart limit reached, terminating host\n");
    exit(1);
  }
  schedule_beam_respawn();
}

void HostController::schedule_beam_respawn() {
  int shift = std::min(beam_restart_attempts_ - 1, 4);
  uint32_t multiplier = static_cast<uint32_t>(1) << shift;
  uint32_t backoff = std::min(config_.restart_backoff_ms * multiplier, 5000u);

  restart_timer_id_ = g_timeout_add(
      static_cast<guint>(backoff),
      +[](gpointer user_data) -> gboolean {
        auto* self = static_cast<HostController*>(user_data);
        self->restart_timer_id_ = 0;
        if (self->config_.beam_enabled && !self->config_.no_beam) {
          self->spawn_beam(false);
        }
        return G_SOURCE_REMOVE;
      },
      this);
}

void HostController::activate_from_argv(const std::vector<std::string>& argv) {
  maybe_respawn_beam_for_activate();
  if (argv.empty()) {
    JsonObject* o = jsonutil::object_new();
    notify_object(server_, "event.system.reopen", o);
  } else {
    for (const auto& a : argv) {
      if (looks_like_scheme(a)) {
        JsonObject* o = jsonutil::object_new();
        json_object_set_string_member(o, "url", a.c_str());
        notify_object(server_, "event.system.open_url", o);
      } else if (g_file_test(a.c_str(), G_FILE_TEST_EXISTS)) {
        JsonObject* o = jsonutil::object_new();
        json_object_set_string_member(o, "path", a.c_str());
        notify_object(server_, "event.system.open_file", o);
      } else {
        JsonObject* o = jsonutil::object_new();
        json_object_set_string_member(o, "url", a.c_str());
        notify_object(server_, "event.system.open_url", o);
      }
    }
  }
  for (auto& [_, w] : windows_) {
    w->show();
    w->raise();
  }
}

void HostController::eval_rpc(const std::string& expr,
                              std::function<void(bool, std::string)> done) {
  if (!initialized_ || !server_.has_client()) {
    done(false, "no initialized Elixir client");
    return;
  }
  JsonObject* o = jsonutil::object_new();
  json_object_set_string_member(o, "expr", expr.c_str());
  JsonNode* n = json_node_alloc();
  json_node_init_object(n, o);
  json_object_unref(o);
  server_.request("rpc.eval", n, [done](JsonNode* result) {
    JsonObject* obj = jsonutil::as_object(result);
    if (auto inspect = jsonutil::object_get_string(obj, "inspect")) {
      done(true, *inspect);
      return;
    }
    done(false, "rpc.eval failed");
  });
}

void HostController::handle_request(JsonNode* id, const std::string& method, JsonNode* params,
                                    RpcServer::ReplyFn reply) {
  auto free_params = [&]() {
    if (params) json_node_free(params);
    if (id) json_node_free(id);
  };

  if (method.rfind("test.", 0) == 0) {
    if (!config_.test_rpc) {
      reply(jsonutil::rpc_error(id, -32003, "Test RPC disabled"));
      free_params();
      return;
    }
    bool async = false;
    JsonNode* result = handle_test(method, params, id, &async);
    if (!async) {
      if (result) {
        // handle_test returns full response for sync
        reply(result);
      }
      free_params();
    } else {
      // async path copied id; free originals
      free_params();
    }
    return;
  }

  if (method != "initialize" && !initialized_) {
    reply(jsonutil::rpc_error(id, -32001, "Not initialized"));
    free_params();
    return;
  }

  if (method == "dialog.choose_file") {
    dialog_choose_async(params_obj(params), false, json_node_copy(id), std::move(reply));
    free_params();
    return;
  }
  if (method == "dialog.choose_directory") {
    dialog_choose_async(params_obj(params), true, json_node_copy(id), std::move(reply));
    free_params();
    return;
  }
  if (method == "dialog.prompt") {
    dialog_prompt_async(params_obj(params), json_node_copy(id), std::move(reply));
    free_params();
    return;
  }

  JsonNode* out = nullptr;
  int err_code = 0;
  std::string err_msg;
  if (!dispatch_ok(method, params, &out, &err_code, &err_msg)) {
    reply(jsonutil::rpc_error(id, err_code, err_msg));
  } else {
    reply(jsonutil::rpc_ok(id, out));
  }
  free_params();
}

bool HostController::dispatch_ok(const std::string& method, JsonNode* params, JsonNode** out_result,
                                 int* err_code, std::string* err_msg) {
  try {
    *out_result = dispatch(method, params);
    return true;
  } catch (const HostError& e) {
    *err_code = e.code;
    *err_msg = e.message;
    return false;
  } catch (const std::exception& e) {
    *err_code = -32603;
    *err_msg = e.what();
    return false;
  }
}

WebWindow* HostController::require_window(JsonObject* params) {
  auto id = jsonutil::object_get_string(params, "window_id");
  if (!id) throw HostError{-32002, "unknown window"};
  auto it = windows_.find(*id);
  if (it == windows_.end()) throw HostError{-32002, "unknown window"};
  return it->second.get();
}

WebWindow* HostController::require_web(JsonObject* params) {
  auto id = jsonutil::object_get_string(params, "webview_id");
  if (id) {
    auto wit = webviews_.find(*id);
    if (wit == webviews_.end()) throw HostError{-32002, "unknown webview"};
    auto it = windows_.find(wit->second);
    if (it == windows_.end()) throw HostError{-32002, "unknown webview"};
    return it->second.get();
  }
  if (jsonutil::object_get_string(params, "window_id")) return require_window(params);
  throw HostError{-32002, "unknown webview"};
}

GtkWindow* HostController::active_or_first_window() const {
  for (const auto& [_, w] : windows_) {
    if (w && w->active()) return w->window();
  }
  for (const auto& [_, w] : windows_) {
    if (w) return w->window();
  }
  return nullptr;
}

void HostController::wire_window(WebWindow* w) {
  w->set_handlers(
      [this](const std::string& window_id) {
        JsonObject* o = jsonutil::object_new();
        json_object_set_string_member(o, "window_id", window_id.c_str());
        notify_object(server_, "event.window.close_requested", o);
      },
      [this](const std::string& window_id, bool focused) {
        JsonObject* o = jsonutil::object_new();
        json_object_set_string_member(o, "window_id", window_id.c_str());
        notify_object(server_, focused ? "event.window.focus" : "event.window.blur", o);
      },
      [this](const std::string& webview_id, const std::string& url) {
        JsonObject* o = jsonutil::object_new();
        json_object_set_string_member(o, "webview_id", webview_id.c_str());
        json_object_set_string_member(o, "url", url.c_str());
        notify_object(server_, "event.webview.new_window", o);
        open_external(url);
      },
      [this](const std::string& webview_id, const std::string& url, bool error,
             const std::string& message) {
        JsonObject* o = jsonutil::object_new();
        json_object_set_string_member(o, "webview_id", webview_id.c_str());
        if (error) {
          json_object_set_string_member(o, "message", message.c_str());
          notify_object(server_, "event.webview.error", o);
        } else {
          json_object_set_string_member(o, "url", url.c_str());
          notify_object(server_, "event.webview.finished", o);
        }
      },
      [this](const std::string& origin, const std::string& type, const std::string& webview_id,
             WebKitPermissionRequest* request) {
        handle_permission(origin, type, webview_id, request);
      });
}

void HostController::open_external(const std::string& url) {
  gchar* xdg_open = g_find_program_in_path("xdg-open");
  if (xdg_open) {
    auto env_map = sanitized_base_env();
    std::vector<std::string> env_store;
    env_store.reserve(env_map.size());
    for (auto& [k, v] : env_map) env_store.push_back(k + "=" + v);
    std::vector<char*> envp;
    for (auto& s : env_store) envp.push_back(s.data());
    envp.push_back(nullptr);

    char* argv[] = {xdg_open, const_cast<char*>(url.c_str()), nullptr};
    GError* err = nullptr;
    if (!g_spawn_async(nullptr, argv, envp.data(), G_SPAWN_DEFAULT, nullptr, nullptr, nullptr,
                       &err)) {
      if (err) g_error_free(err);
      g_app_info_launch_default_for_uri(url.c_str(), nullptr, nullptr);
    }
    g_free(xdg_open);
    return;
  }
  g_app_info_launch_default_for_uri(url.c_str(), nullptr, nullptr);
}

void HostController::handle_permission(const std::string& origin, const std::string& type,
                                       const std::string& webview_id,
                                       WebKitPermissionRequest* request) {
  auto policy = permission_policy_[origin][type];
  if (policy.empty()) policy = "ask";
  if (policy == "allow") {
    webkit_permission_request_allow(request);
    g_object_unref(request);
    return;
  }
  if (policy == "deny") {
    webkit_permission_request_deny(request);
    g_object_unref(request);
    return;
  }

  JsonObject* o = jsonutil::object_new();
  json_object_set_string_member(o, "origin", origin.c_str());
  json_object_set_string_member(o, "type", type.c_str());
  json_object_set_string_member(o, "webview_id", webview_id.c_str());
  JsonNode* params = json_node_alloc();
  json_node_init_object(params, o);
  json_object_unref(o);

  server_.request("permission.request", params, [request](JsonNode* result) {
    std::string decision = "ask";
    if (auto* obj = jsonutil::as_object(result)) {
      decision = jsonutil::object_get_string(obj, "decision").value_or("ask");
    }
    if (decision == "allow") {
      webkit_permission_request_allow(request);
    } else if (decision == "deny") {
      webkit_permission_request_deny(request);
    } else {
      // ask -> allow triggers OS/portal prompts when applicable
      webkit_permission_request_allow(request);
    }
    g_object_unref(request);
  });
}

JsonNode* HostController::window_open(JsonObject* params) {
  auto title = jsonutil::object_get_string(params, "title").value_or("Desktop");
  int width = static_cast<int>(jsonutil::object_get_int(params, "width").value_or(800));
  int height = static_cast<int>(jsonutil::object_get_int(params, "height").value_or(600));
  auto window_id = next_id("w");
  auto webview_id = next_id("v");
  auto win = std::make_unique<WebWindow>(window_id, webview_id, title, width, height);
  wire_window(win.get());
  if (auto mw = jsonutil::object_get_int(params, "min_width")) {
    auto mh = jsonutil::object_get_int(params, "min_height").value_or(0);
    win->set_min_size(static_cast<int>(*mw), static_cast<int>(mh));
  }
  if (auto icon_id = jsonutil::object_get_string(params, "icon_id")) {
    auto it = icons_.find(*icon_id);
    if (it != icons_.end()) win->set_icon(it->second.pixbuf);
  }
  bool hidden = jsonutil::object_get_bool(params, "hidden").value_or(false);
  if (!hidden) win->show();
  webviews_[webview_id] = window_id;
  windows_[window_id] = std::move(win);

  JsonObject* o = jsonutil::object_new();
  json_object_set_string_member(o, "window_id", window_id.c_str());
  json_object_set_string_member(o, "webview_id", webview_id.c_str());
  JsonNode* n = json_node_alloc();
  json_node_init_object(n, o);
  json_object_unref(o);
  return n;
}

JsonNode* HostController::window_close(JsonObject* params) {
  auto* w = require_window(params);
  auto wid = w->window_id();
  for (auto it = webviews_.begin(); it != webviews_.end();) {
    if (it->second == wid)
      it = webviews_.erase(it);
    else
      ++it;
  }
  windows_.erase(wid);
  return jsonutil::bool_node(true);
}

void HostController::append_menu_node(GMenu* menu, std::vector<MenuItemModel>* items_out,
                                      JsonNode* node, MenuEntry& entry,
                                      const std::string& menu_id) {
  JsonObject* obj = jsonutil::as_object(node);
  if (!obj) return;
  auto tag = jsonutil::object_get_string(obj, "tag").value_or("");
  if (tag == "hr") {
    g_menu_append_section(menu, nullptr, G_MENU_MODEL(g_menu_new()));
    if (items_out) {
      MenuItemModel sep;
      sep.separator = true;
      items_out->push_back(std::move(sep));
    }
    return;
  }
  JsonObject* attrs = nullptr;
  if (auto* a = jsonutil::object_get(obj, "attrs")) attrs = jsonutil::as_object(a);

  auto label_from_children = [&]() -> std::string {
    if (auto* kids = jsonutil::as_array(jsonutil::object_get(obj, "children"))) {
      if (json_array_get_length(kids) > 0) {
        if (auto s = jsonutil::as_string(json_array_get_element(kids, 0))) return *s;
      }
    }
    if (attrs) return jsonutil::object_get_string(attrs, "label").value_or("");
    return "";
  };

  if (tag == "menu") {
    std::string label =
        attrs ? jsonutil::object_get_string(attrs, "label").value_or(label_from_children())
              : label_from_children();
    GMenu* sub = g_menu_new();
    MenuItemModel sub_model;
    sub_model.label = label;
    sub_model.enabled = !attr_truthy(attrs, "disabled");
    if (auto* kids = jsonutil::as_array(jsonutil::object_get(obj, "children"))) {
      guint n = json_array_get_length(kids);
      for (guint i = 0; i < n; i++) {
        append_menu_node(sub, items_out ? &sub_model.children : nullptr,
                         json_array_get_element(kids, i), entry, menu_id);
      }
    }
    g_menu_append_submenu(menu, label.c_str(), G_MENU_MODEL(sub));
    g_object_unref(sub);
    if (items_out) items_out->push_back(std::move(sub_model));
    return;
  }

  if (tag == "item") {
    std::string label = label_from_children();
    std::string onclick =
        attrs ? jsonutil::object_get_string(attrs, "onclick").value_or("") : "";
    bool enabled = !attr_truthy(attrs, "disabled");
    bool checked = attr_truthy(attrs, "checked");
    std::string type = attrs ? jsonutil::object_get_string(attrs, "type").value_or("") : "";
    std::string toggle_type;
    if (type == "checkbox") toggle_type = "checkmark";
    else if (type == "radio") toggle_type = "radio";

    std::string action = "item" + std::to_string(entry.onclicks.size() + 1);
    std::string detailed = entry.action_group_name + "." + action;
    entry.onclicks[action] = onclick;
    auto* simple = g_simple_action_new(action.c_str(), nullptr);
    g_simple_action_set_enabled(simple, enabled ? TRUE : FALSE);
    g_signal_connect(
        simple, "activate",
        G_CALLBACK(+[](GSimpleAction* act, GVariant*, gpointer user) {
          auto* self = static_cast<HostController*>(user);
          const gchar* name = g_action_get_name(G_ACTION(act));
          for (auto& [mid, ment] : self->menus_) {
            auto it = ment.onclicks.find(name);
            if (it == ment.onclicks.end()) continue;
            JsonObject* o = jsonutil::object_new();
            json_object_set_string_member(o, "menu_id", mid.c_str());
            json_object_set_string_member(o, "onclick", it->second.c_str());
            notify_object(self->server_, "event.menu.click", o);
            break;
          }
        }),
        this);
    g_action_map_add_action(G_ACTION_MAP(entry.action_group), G_ACTION(simple));
    g_object_unref(simple);
    g_menu_append(menu, label.c_str(), detailed.c_str());

    if (items_out) {
      MenuItemModel item_model;
      item_model.label = label;
      item_model.onclick = onclick;
      item_model.enabled = enabled;
      item_model.checked = checked;
      item_model.toggle_type = toggle_type;
      items_out->push_back(std::move(item_model));
    }
  }
}

void HostController::build_menu_into(GMenu* menu, std::vector<MenuItemModel>* items_out,
                                     JsonNode* dom, MenuEntry& entry, const std::string& menu_id) {
  if (!dom) return;
  JsonObject* root = jsonutil::as_object(dom);
  JsonArray* children = nullptr;
  if (root) {
    auto tag = jsonutil::object_get_string(root, "tag").value_or("");
    if (tag == "menubar" || tag == "menu") {
      children = jsonutil::as_array(jsonutil::object_get(root, "children"));
    }
  }
  if (!children) children = jsonutil::as_array(dom);
  if (!children) return;
  guint n = json_array_get_length(children);
  for (guint i = 0; i < n; i++) {
    append_menu_node(menu, items_out, json_array_get_element(children, i), entry, menu_id);
  }
}

JsonNode* HostController::menu_create(JsonObject* params) {
  auto id = next_id("m");
  MenuEntry entry;
  entry.menu = g_menu_new();
  entry.action_group_name = "edw" + id;
  entry.action_group = g_simple_action_group_new();
  build_menu_into(entry.menu, &entry.items, jsonutil::object_get(params, "dom"), entry, id);
  menus_[id] = std::move(entry);

  JsonObject* o = jsonutil::object_new();
  json_object_set_string_member(o, "menu_id", id.c_str());
  JsonNode* n = json_node_alloc();
  json_node_init_object(n, o);
  json_object_unref(o);
  return n;
}

JsonNode* HostController::menu_update(JsonObject* params) {
  auto id = jsonutil::object_get_string(params, "menu_id");
  if (!id) throw HostError{-32602, "menu_id"};
  auto it = menus_.find(*id);
  if (it == menus_.end()) throw HostError{-32002, "unknown menu"};
  if (it->second.menu) g_object_unref(it->second.menu);
  if (it->second.action_group) g_object_unref(it->second.action_group);
  it->second.menu = g_menu_new();
  it->second.action_group = g_simple_action_group_new();
  it->second.onclicks.clear();
  it->second.items.clear();
  it->second.action_group_name = "edw" + *id;
  build_menu_into(it->second.menu, &it->second.items, jsonutil::object_get(params, "dom"),
                  it->second, *id);

  for (auto& [_, w] : windows_) {
    if (w && w->menubar_menu_id() == *id) {
      gtk_widget_insert_action_group(GTK_WIDGET(w->window()),
                                     it->second.action_group_name.c_str(),
                                     G_ACTION_GROUP(it->second.action_group));
      w->set_menubar(*id, G_MENU_MODEL(it->second.menu));
    }
  }
  for (auto& [_, t] : trays_) {
    if (t.menu_id == *id && t.sni) {
      t.sni->set_menu(*id, it->second.items);
    }
  }
  return jsonutil::bool_node(true);
}

JsonNode* HostController::tray_create(JsonObject* params) {
  auto id = next_id("tray");
  TrayEntry t;
  t.icon_id = jsonutil::object_get_string(params, "icon_id").value_or("");
  t.menu_id = jsonutil::object_get_string(params, "menu_id").value_or("");
  t.sni = std::make_unique<SniTray>(
      id, config_.resolved_app_id(),
      [this](const std::string& tray_id) {
        JsonObject* o = jsonutil::object_new();
        json_object_set_string_member(o, "tray_id", tray_id.c_str());
        notify_object(server_, "event.tray.click", o);
      },
      [this](const std::string& menu_id, const std::string& onclick) {
        JsonObject* o = jsonutil::object_new();
        json_object_set_string_member(o, "menu_id", menu_id.c_str());
        json_object_set_string_member(o, "onclick", onclick.c_str());
        notify_object(server_, "event.menu.click", o);
      });
  if (!t.icon_id.empty()) {
    auto iit = icons_.find(t.icon_id);
    if (iit != icons_.end()) t.sni->set_icon(iit->second.pixbuf);
  }
  if (!t.menu_id.empty()) {
    auto mit = menus_.find(t.menu_id);
    if (mit != menus_.end()) t.sni->set_menu(t.menu_id, mit->second.items);
  }
  trays_[id] = std::move(t);

  JsonObject* o = jsonutil::object_new();
  json_object_set_string_member(o, "tray_id", id.c_str());
  JsonNode* n = json_node_alloc();
  json_node_init_object(n, o);
  json_object_unref(o);
  return n;
}

JsonNode* HostController::icon_create(JsonObject* params) {
  auto id = next_id("icon");
  IconEntry icon;
  if (auto path = jsonutil::object_get_string(params, "path")) {
    icon.path = *path;
    GError* err = nullptr;
    icon.pixbuf = gdk_pixbuf_new_from_file(path->c_str(), &err);
    if (err) {
      g_error_free(err);
      icon.pixbuf = nullptr;
    }
  } else if (auto b64 = jsonutil::object_get_string(params, "png_base64")) {
    icon.png = base64_decode(*b64);
    icon.pixbuf = pixbuf_from_png_bytes(icon.png);
  }
  icons_[id] = std::move(icon);
  JsonObject* o = jsonutil::object_new();
  json_object_set_string_member(o, "icon_id", id.c_str());
  JsonNode* n = json_node_alloc();
  json_node_init_object(n, o);
  json_object_unref(o);
  return n;
}

void HostController::erase_notification(const std::string& id, bool close_banner) {
  auto it = notifications_.find(id);
  if (it == notifications_.end()) return;
  if (it->second) cleanup_notification_entry(*it->second, close_banner);
  notifications_.erase(it);
}

JsonNode* HostController::notification_show(JsonObject* params) {
  auto id = jsonutil::object_get_string(params, "id").value_or(next_id("n"));
  auto title = jsonutil::object_get_string(params, "title").value_or("");
  auto message = jsonutil::object_get_string(params, "message").value_or("");
  auto timeout = jsonutil::object_get_int(params, "timeout");

  erase_notification(id);

  auto entry = std::make_shared<NotificationEntry>();
  entry->id = id;
  entry->host = this;
  entry->handle = notify_notification_new(title.c_str(), message.c_str(), nullptr);
  if (timeout) {
    gint ms = (*timeout < 0) ? NOTIFY_EXPIRES_DEFAULT
                             : (*timeout == 0 ? NOTIFY_EXPIRES_NEVER
                                              : static_cast<gint>(*timeout));
    notify_notification_set_timeout(entry->handle, ms);
  }

  auto* click_weak = new std::weak_ptr<NotificationEntry>(entry);
  notify_notification_add_action(
      entry->handle, "default", "Open",
      +[](NotifyNotification*, char*, gpointer user_data) {
        auto* wp = static_cast<std::weak_ptr<NotificationEntry>*>(user_data);
        if (auto sp = wp->lock()) {
          sp->clicked = true;
          JsonObject* o = jsonutil::object_new();
          json_object_set_string_member(o, "notification_id", sp->id.c_str());
          notify_object(sp->host->server_, "event.notification.click", o);
        }
      },
      click_weak,
      +[](gpointer user_data) {
        delete static_cast<std::weak_ptr<NotificationEntry>*>(user_data);
      });

  auto* closed_weak = new std::weak_ptr<NotificationEntry>(entry);
  entry->closed_handler = g_signal_connect_data(
      entry->handle, "closed",
      G_CALLBACK(+[](NotifyNotification*, gpointer user_data) {
        auto* wp = static_cast<std::weak_ptr<NotificationEntry>*>(user_data);
        if (auto sp = wp->lock()) {
          HostController* host = sp->host;
          std::string nid = sp->id;
          bool was_clicked = sp->clicked;
          if (!was_clicked) {
            JsonObject* o = jsonutil::object_new();
            json_object_set_string_member(o, "notification_id", nid.c_str());
            notify_object(host->server_, "event.notification.dismiss", o);
          }
          host->erase_notification(nid, false);
        }
      }),
      closed_weak,
      +[](gpointer user_data, GClosure*) {
        delete static_cast<std::weak_ptr<NotificationEntry>*>(user_data);
      },
      static_cast<GConnectFlags>(0));

  GError* err = nullptr;
  if (!notify_notification_show(entry->handle, &err)) {
    fprintf(stderr, "notification: %s: %s\n", title.c_str(), message.c_str());
    if (err) g_error_free(err);
    cleanup_notification_entry(*entry, false);
  } else {
    notifications_[id] = entry;
  }

  JsonObject* o = jsonutil::object_new();
  json_object_set_string_member(o, "notification_id", id.c_str());
  JsonNode* node = json_node_alloc();
  json_node_init_object(node, o);
  json_object_unref(o);
  return node;
}

JsonNode* HostController::notification_close(JsonObject* params) {
  if (auto id = jsonutil::object_get_string(params, "notification_id")) {
    erase_notification(*id, true);
  }
  return jsonutil::bool_node(true);
}

void HostController::dialog_choose_async(JsonObject* params, bool directories, JsonNode* id_copy,
                                         RpcServer::ReplyFn reply) {
  auto title = jsonutil::object_get_string(params, "title")
                   .value_or(directories ? "Select Folder" : "Select File");
  auto default_path = jsonutil::object_get_string(params, "default_path");
  GtkWindow* parent = active_or_first_window();

#ifdef EDW_GTK3
  GtkWidget* dlg = gtk_file_chooser_dialog_new(
      title.c_str(), parent,
      directories ? GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER : GTK_FILE_CHOOSER_ACTION_OPEN,
      "_Cancel", GTK_RESPONSE_CANCEL, directories ? "_Select" : "_Open", GTK_RESPONSE_ACCEPT,
      nullptr);
  if (default_path && !default_path->empty()) {
    if (g_file_test(default_path->c_str(), G_FILE_TEST_IS_DIR)) {
      gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dlg), default_path->c_str());
    } else if (!directories && g_file_test(default_path->c_str(), G_FILE_TEST_EXISTS)) {
      gtk_file_chooser_set_filename(GTK_FILE_CHOOSER(dlg), default_path->c_str());
    } else {
      gchar* dir = g_path_get_dirname(default_path->c_str());
      if (dir && g_file_test(dir, G_FILE_TEST_IS_DIR)) {
        gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dlg), dir);
      }
      g_free(dir);
    }
  }
  struct Ctx {
    JsonNode* id;
    RpcServer::ReplyFn reply;
    bool replied = false;
  };
  auto* ctx = new Ctx{id_copy, std::move(reply)};
  g_signal_connect(
      dlg, "response",
      G_CALLBACK(+[](GtkDialog* d, gint response_id, gpointer user_data) {
        auto* ctx = static_cast<Ctx*>(user_data);
        if (ctx->replied) return;
        ctx->replied = true;
        JsonNode* res = nullptr;
        if (response_id == GTK_RESPONSE_ACCEPT) {
          gchar* path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(d));
          if (path) {
            JsonObject* o = jsonutil::object_new();
            json_object_set_string_member(o, "path", path);
            res = json_node_alloc();
            json_node_init_object(res, o);
            json_object_unref(o);
            g_free(path);
          }
        }
        ctx->reply(jsonutil::rpc_ok(ctx->id, res));
        json_node_free(ctx->id);
        gtk_widget_destroy(GTK_WIDGET(d));
        delete ctx;
      }),
      ctx);
  gtk_widget_show_all(dlg);
#elif GTK_CHECK_VERSION(4, 10, 0)
  GtkFileDialog* dlg = gtk_file_dialog_new();
  gtk_file_dialog_set_title(dlg, title.c_str());
  if (default_path && !default_path->empty()) {
    if (g_file_test(default_path->c_str(), G_FILE_TEST_IS_DIR)) {
      GFile* folder = g_file_new_for_path(default_path->c_str());
      gtk_file_dialog_set_initial_folder(dlg, folder);
      g_object_unref(folder);
    } else if (!directories && g_file_test(default_path->c_str(), G_FILE_TEST_EXISTS)) {
      GFile* file = g_file_new_for_path(default_path->c_str());
      gtk_file_dialog_set_initial_file(dlg, file);
      g_object_unref(file);
    } else {
      gchar* dir = g_path_get_dirname(default_path->c_str());
      if (dir && g_file_test(dir, G_FILE_TEST_IS_DIR)) {
        GFile* folder = g_file_new_for_path(dir);
        gtk_file_dialog_set_initial_folder(dlg, folder);
        g_object_unref(folder);
      }
      g_free(dir);
    }
  }
  struct Ctx {
    JsonNode* id;
    RpcServer::ReplyFn reply;
    bool directories;
  };
  auto* ctx = new Ctx{id_copy, std::move(reply), directories};
  auto finish_cb = +[](GObject* source, GAsyncResult* res, gpointer user_data) {
    auto* ctx = static_cast<Ctx*>(user_data);
    GError* err = nullptr;
    GFile* file = ctx->directories
                      ? gtk_file_dialog_select_folder_finish(GTK_FILE_DIALOG(source), res, &err)
                      : gtk_file_dialog_open_finish(GTK_FILE_DIALOG(source), res, &err);
    if (err) g_error_free(err);
    JsonNode* out = nullptr;
    if (file) {
      gchar* path = g_file_get_path(file);
      if (path) {
        JsonObject* o = jsonutil::object_new();
        json_object_set_string_member(o, "path", path);
        out = json_node_alloc();
        json_node_init_object(out, o);
        json_object_unref(o);
        g_free(path);
      }
      g_object_unref(file);
    }
    ctx->reply(jsonutil::rpc_ok(ctx->id, out));
    json_node_free(ctx->id);
    g_object_unref(source);
    delete ctx;
  };
  if (directories) {
    gtk_file_dialog_select_folder(dlg, parent, nullptr, finish_cb, ctx);
  } else {
    gtk_file_dialog_open(dlg, parent, nullptr, finish_cb, ctx);
  }
#else
  GtkFileChooserNative* dlg = gtk_file_chooser_native_new(
      title.c_str(), parent,
      directories ? GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER : GTK_FILE_CHOOSER_ACTION_OPEN,
      directories ? "_Select" : "_Open", "_Cancel");
  if (default_path && !default_path->empty()) {
    GFile* folder = g_file_new_for_path(default_path->c_str());
    gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dlg), folder, nullptr);
    g_object_unref(folder);
  }
  struct Ctx {
    JsonNode* id;
    RpcServer::ReplyFn reply;
  };
  auto* ctx = new Ctx{id_copy, std::move(reply)};
  g_signal_connect(
      dlg, "response",
      G_CALLBACK(+[](GtkNativeDialog* d, gint response_id, gpointer user_data) {
        auto* ctx = static_cast<Ctx*>(user_data);
        JsonNode* res = nullptr;
        if (response_id == GTK_RESPONSE_ACCEPT) {
          GFile* file = gtk_file_chooser_get_file(GTK_FILE_CHOOSER(d));
          if (file) {
            gchar* path = g_file_get_path(file);
            if (path) {
              JsonObject* o = jsonutil::object_new();
              json_object_set_string_member(o, "path", path);
              res = json_node_alloc();
              json_node_init_object(res, o);
              json_object_unref(o);
              g_free(path);
            }
            g_object_unref(file);
          }
        }
        ctx->reply(jsonutil::rpc_ok(ctx->id, res));
        json_node_free(ctx->id);
        g_object_unref(d);
        delete ctx;
      }),
      ctx);
  gtk_native_dialog_show(GTK_NATIVE_DIALOG(dlg));
#endif
}

void HostController::dialog_prompt_async(JsonObject* params, JsonNode* id_copy,
                                         RpcServer::ReplyFn reply) {
  auto title = jsonutil::object_get_string(params, "title").value_or("Prompt");
  auto message = jsonutil::object_get_string(params, "message").value_or("");
  auto default_val = jsonutil::object_get_string(params, "default_value").value_or("");
  GtkWindow* parent = active_or_first_window();

#ifdef EDW_GTK3
  GtkWidget* dlg = gtk_dialog_new_with_buttons(title.c_str(), parent, GTK_DIALOG_MODAL, "_Cancel",
                                               GTK_RESPONSE_CANCEL, "_OK", GTK_RESPONSE_OK,
                                               nullptr);
  gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_OK);
  gtk_window_set_default_size(GTK_WINDOW(dlg), 380, 140);

  GtkWidget* area = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
  GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
  gtk_container_set_border_width(GTK_CONTAINER(box), 12);
  GtkWidget* label = gtk_label_new(message.c_str());
  gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
  gtk_label_set_line_wrap(GTK_LABEL(label), TRUE);
  GtkWidget* entry = gtk_entry_new();
  gtk_entry_set_text(GTK_ENTRY(entry), default_val.c_str());
  gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);
  gtk_box_pack_start(GTK_BOX(box), label, FALSE, FALSE, 0);
  gtk_box_pack_start(GTK_BOX(box), entry, FALSE, FALSE, 0);
  gtk_container_add(GTK_CONTAINER(area), box);

  struct Ctx {
    JsonNode* id;
    RpcServer::ReplyFn reply;
    GtkEntry* entry;
    bool replied = false;
  };
  auto* ctx = new Ctx{id_copy, std::move(reply), GTK_ENTRY(entry)};
  g_signal_connect(
      dlg, "response",
      G_CALLBACK(+[](GtkDialog* d, gint response_id, gpointer user_data) {
        auto* ctx = static_cast<Ctx*>(user_data);
        if (ctx->replied) return;
        ctx->replied = true;
        JsonNode* res = nullptr;
        if (response_id == GTK_RESPONSE_OK) {
          const gchar* text = gtk_entry_get_text(ctx->entry);
          JsonObject* o = jsonutil::object_new();
          json_object_set_string_member(o, "value", text ? text : "");
          res = json_node_alloc();
          json_node_init_object(res, o);
          json_object_unref(o);
        }
        ctx->reply(jsonutil::rpc_ok(ctx->id, res));
        json_node_free(ctx->id);
        gtk_widget_destroy(GTK_WIDGET(d));
        delete ctx;
      }),
      ctx);
  gtk_widget_show_all(dlg);
#else
  GtkWindow* dlg = GTK_WINDOW(gtk_window_new());
  gtk_window_set_title(dlg, title.c_str());
  gtk_window_set_modal(dlg, TRUE);
  gtk_window_set_default_size(dlg, 380, 140);
  if (parent) gtk_window_set_transient_for(dlg, parent);

  GtkWidget* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
  gtk_widget_set_margin_start(box, 16);
  gtk_widget_set_margin_end(box, 16);
  gtk_widget_set_margin_top(box, 16);
  gtk_widget_set_margin_bottom(box, 16);

  GtkWidget* label = gtk_label_new(message.c_str());
  gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
  gtk_label_set_wrap(GTK_LABEL(label), TRUE);

  GtkWidget* entry = gtk_entry_new();
  gtk_entry_buffer_set_text(gtk_entry_get_buffer(GTK_ENTRY(entry)), default_val.c_str(), -1);

  GtkWidget* buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
  gtk_widget_set_halign(buttons, GTK_ALIGN_END);
  GtkWidget* cancel_btn = gtk_button_new_with_label("Cancel");
  GtkWidget* ok_btn = gtk_button_new_with_label("OK");
  gtk_box_append(GTK_BOX(buttons), cancel_btn);
  gtk_box_append(GTK_BOX(buttons), ok_btn);

  gtk_box_append(GTK_BOX(box), label);
  gtk_box_append(GTK_BOX(box), entry);
  gtk_box_append(GTK_BOX(box), buttons);
  gtk_window_set_child(dlg, box);
  gtk_window_set_default_widget(dlg, ok_btn);

  struct Ctx {
    GtkWindow* dlg;
    GtkEntry* entry;
    JsonNode* id;
    RpcServer::ReplyFn reply;
    bool replied = false;

    void finish(bool accepted, bool destroy) {
      if (replied) return;
      replied = true;
      JsonNode* res = nullptr;
      if (accepted) {
        const gchar* text = gtk_entry_buffer_get_text(gtk_entry_get_buffer(entry));
        JsonObject* o = jsonutil::object_new();
        json_object_set_string_member(o, "value", text ? text : "");
        res = json_node_alloc();
        json_node_init_object(res, o);
        json_object_unref(o);
      }
      reply(jsonutil::rpc_ok(id, res));
      json_node_free(id);
      if (destroy) gtk_window_destroy(dlg);
    }
  };
  auto ctx = std::make_shared<Ctx>();
  ctx->dlg = dlg;
  ctx->entry = GTK_ENTRY(entry);
  ctx->id = id_copy;
  ctx->reply = std::move(reply);

  auto free_ctx = +[](gpointer data, GClosure*) { delete static_cast<std::shared_ptr<Ctx>*>(data); };

  g_signal_connect_data(
      ok_btn, "clicked",
      G_CALLBACK(+[](GtkButton*, gpointer data) {
        (*static_cast<std::shared_ptr<Ctx>*>(data))->finish(true, true);
      }),
      new std::shared_ptr<Ctx>(ctx), free_ctx, static_cast<GConnectFlags>(0));

  g_signal_connect_data(
      entry, "activate",
      G_CALLBACK(+[](GtkEntry*, gpointer data) {
        (*static_cast<std::shared_ptr<Ctx>*>(data))->finish(true, true);
      }),
      new std::shared_ptr<Ctx>(ctx), free_ctx, static_cast<GConnectFlags>(0));

  g_signal_connect_data(
      cancel_btn, "clicked",
      G_CALLBACK(+[](GtkButton*, gpointer data) {
        (*static_cast<std::shared_ptr<Ctx>*>(data))->finish(false, true);
      }),
      new std::shared_ptr<Ctx>(ctx), free_ctx, static_cast<GConnectFlags>(0));

  g_signal_connect_data(
      dlg, "close-request",
      G_CALLBACK(+[](GtkWindow*, gpointer data) -> gboolean {
        (*static_cast<std::shared_ptr<Ctx>*>(data))->finish(false, false);
        return FALSE;
      }),
      new std::shared_ptr<Ctx>(ctx), free_ctx, static_cast<GConnectFlags>(0));

  gtk_window_present(dlg);
#endif
}

JsonNode* HostController::dispatch(const std::string& method, JsonNode* params) {
  JsonObject* p = params_obj(params);

  if (method == "initialize") {
    stop_disconnect_watchdog();
    reset_session();
    initialized_ = true;
    beam_restart_attempts_ = 0;
    startup_failures_ = 0;
    JsonObject* caps = jsonutil::object_new();
    json_object_set_boolean_member(caps, "window", TRUE);
    json_object_set_boolean_member(caps, "webview", TRUE);
    json_object_set_boolean_member(caps, "menu", TRUE);
    json_object_set_boolean_member(caps, "tray", TRUE);
    json_object_set_boolean_member(caps, "notification", TRUE);
    json_object_set_boolean_member(caps, "permission", TRUE);
    json_object_set_boolean_member(caps, "media", TRUE);
    json_object_set_boolean_member(caps, "test_rpc", config_.test_rpc);

    JsonObject* o = jsonutil::object_new();
    json_object_set_int_member(o, "protocol_version", 1);
    json_object_set_string_member(o, "platform", "linux");
    JsonNode* caps_node = json_node_alloc();
    json_node_init_object(caps_node, caps);
    json_object_unref(caps);
    json_object_set_member(o, "capabilities", caps_node);
    JsonNode* n = json_node_alloc();
    json_node_init_object(n, o);
    json_object_unref(o);
    return n;
  }

  if (method == "window.open") return window_open(p);
  if (method == "window.close" || method == "window.destroy") return window_close(p);
  if (method == "window.show") {
    auto* w = require_window(p);
    bool show = jsonutil::object_get_bool(p, "show").value_or(true);
    if (show)
      w->show();
    else
      w->hide();
    return jsonutil::bool_node(true);
  }
  if (method == "window.hide") {
    require_window(p)->hide();
    return jsonutil::bool_node(true);
  }
  if (method == "window.set_title") {
    auto* w = require_window(p);
    w->set_title(jsonutil::object_get_string(p, "title").value_or(""));
    return jsonutil::bool_node(true);
  }
  if (method == "window.set_min_size") {
    auto* w = require_window(p);
    w->set_min_size(static_cast<int>(jsonutil::object_get_int(p, "width").value_or(0)),
                    static_cast<int>(jsonutil::object_get_int(p, "height").value_or(0)));
    return jsonutil::bool_node(true);
  }
  if (method == "window.set_icon") {
    auto* w = require_window(p);
    if (auto icon_id = jsonutil::object_get_string(p, "icon_id")) {
      auto it = icons_.find(*icon_id);
      if (it != icons_.end()) w->set_icon(it->second.pixbuf);
    }
    return jsonutil::bool_node(true);
  }
  if (method == "window.set_menubar") {
    auto* w = require_window(p);
    if (auto menu_id = jsonutil::object_get_string(p, "menu_id")) {
      auto it = menus_.find(*menu_id);
      if (it != menus_.end()) {
        gtk_widget_insert_action_group(GTK_WIDGET(w->window()), it->second.action_group_name.c_str(),
                                       G_ACTION_GROUP(it->second.action_group));
        w->set_menubar(*menu_id, G_MENU_MODEL(it->second.menu));
      }
    }
    return jsonutil::bool_node(true);
  }
  if (method == "window.iconize") {
    require_window(p)->iconize(jsonutil::object_get_bool(p, "iconize").value_or(false));
    return jsonutil::bool_node(true);
  }
  if (method == "window.shown") return jsonutil::bool_node(require_window(p)->shown());
  if (method == "window.active") return jsonutil::bool_node(require_window(p)->active());
  if (method == "window.raise") {
    require_window(p)->raise();
    return jsonutil::bool_node(true);
  }
  if (method == "window.close_veto") {
    require_window(p);
    return jsonutil::bool_node(true);
  }

  if (method == "webview.load_url") {
    auto* w = require_web(p);
    auto url = jsonutil::object_get_string(p, "url");
    if (!url) throw HostError{-32602, "url required"};
    w->load_url(*url);
    return jsonutil::bool_node(true);
  }
  if (method == "webview.reload") {
    require_web(p)->reload();
    return jsonutil::bool_node(true);
  }
  if (method == "webview.current_url") {
    return jsonutil::string_node(require_web(p)->current_url());
  }
  if (method == "webview.rebuild") {
    auto* w = require_window(p);
    auto new_id = next_id("v");
    for (auto it = webviews_.begin(); it != webviews_.end();) {
      if (it->second == w->window_id())
        it = webviews_.erase(it);
      else
        ++it;
    }
    auto vid = w->rebuild(new_id);
    webviews_[vid] = w->window_id();
    JsonObject* o = jsonutil::object_new();
    json_object_set_string_member(o, "webview_id", vid.c_str());
    JsonNode* n = json_node_alloc();
    json_node_init_object(n, o);
    json_object_unref(o);
    return n;
  }
  if (method == "webview.set_context_menu") {
    require_web(p)->set_context_menu_enabled(
        jsonutil::object_get_bool(p, "enabled").value_or(false));
    return jsonutil::bool_node(true);
  }

  if (method == "menu.create") return menu_create(p);
  if (method == "menu.update") return menu_update(p);
  if (method == "menu.destroy") {
    if (auto id = jsonutil::object_get_string(p, "menu_id")) {
      auto it = menus_.find(*id);
      if (it != menus_.end()) {
        if (it->second.menu) g_object_unref(it->second.menu);
        if (it->second.action_group) g_object_unref(it->second.action_group);
        menus_.erase(it);
      }
    }
    return jsonutil::bool_node(true);
  }
  if (method == "menu.set_apple") {
    // n/a on Linux — successful no-op
    return jsonutil::bool_node(true);
  }

  if (method == "tray.create") return tray_create(p);
  if (method == "tray.set_icon") {
    auto id = jsonutil::object_get_string(p, "tray_id");
    if (!id || trays_.find(*id) == trays_.end()) return jsonutil::bool_node(false);
    auto icon_id = jsonutil::object_get_string(p, "icon_id").value_or("");
    trays_[*id].icon_id = icon_id;
    GdkPixbuf* pb = nullptr;
    if (!icon_id.empty()) {
      auto iit = icons_.find(icon_id);
      if (iit != icons_.end()) pb = iit->second.pixbuf;
    }
    if (trays_[*id].sni) trays_[*id].sni->set_icon(pb);
    return jsonutil::bool_node(true);
  }
  if (method == "tray.set_menu") {
    auto id = jsonutil::object_get_string(p, "tray_id");
    if (!id || trays_.find(*id) == trays_.end()) return jsonutil::bool_node(false);
    auto menu_id = jsonutil::object_get_string(p, "menu_id").value_or("");
    trays_[*id].menu_id = menu_id;
    std::vector<MenuItemModel> items;
    if (!menu_id.empty()) {
      auto mit = menus_.find(menu_id);
      if (mit != menus_.end()) items = mit->second.items;
    }
    if (trays_[*id].sni) trays_[*id].sni->set_menu(menu_id, items);
    return jsonutil::bool_node(true);
  }
  if (method == "tray.destroy") {
    if (auto id = jsonutil::object_get_string(p, "tray_id")) trays_.erase(*id);
    return jsonutil::bool_node(true);
  }

  if (method == "notification.show") return notification_show(p);
  if (method == "notification.close") return notification_close(p);

  if (method == "icon.create") return icon_create(p);
  if (method == "icon.destroy") {
    if (auto id = jsonutil::object_get_string(p, "icon_id")) {
      auto it = icons_.find(*id);
      if (it != icons_.end()) {
        if (it->second.pixbuf) g_object_unref(it->second.pixbuf);
        icons_.erase(it);
      }
    }
    return jsonutil::bool_node(true);
  }

  if (method == "system.open_url") {
    if (auto url = jsonutil::object_get_string(p, "url")) open_external(*url);
    return jsonutil::bool_node(true);
  }
  if (method == "system.locale") {
    const gchar* lang = g_getenv("LANG");
    if (!lang || !*lang) lang = setlocale(LC_ALL, nullptr);
    std::string loc = lang ? lang : "en_US";
    // normalize to lowercase identifier-ish
    for (auto& c : loc) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    auto dot = loc.find('.');
    if (dot != std::string::npos) loc = loc.substr(0, dot);
    return jsonutil::string_node(loc);
  }
  if (method == "system.os_description") {
    struct utsname u {};
    uname(&u);
    std::string desc = std::string("Linux ") + u.release;
    return jsonutil::string_node(desc);
  }
  if (method == "system.prepare_quit") {
    // Elixir signals a clean shutdown. Open a short window so the next BEAM
    // exit does not respawn; the host then exits itself.
    stop_restart_kill_timer();
    stop_disconnect_watchdog();
    restart_requested_ = false;
    quit_initiated_ = true;
    mark_prepare_quit_window();
    return jsonutil::bool_node(true);
  }
  if (method == "system.restart") {
    if (config_.lifetime != Lifetime::Reconnect || !config_.beam_enabled || config_.no_beam ||
        beam_pid_ <= 0) {
      return jsonutil::bool_node(false);
    }
    gint64 raw_grace = jsonutil::object_get_int(p, "grace_ms").value_or(kDefaultRestartGraceMs);
    if (raw_grace < 0) raw_grace = 0;
    if (raw_grace > static_cast<gint64>(kMaxRestartGraceMs)) {
      raw_grace = static_cast<gint64>(kMaxRestartGraceMs);
    }
    guint grace_ms = static_cast<guint>(raw_grace);
    quit_initiated_ = false;
    expected_beam_exit_until_us_ = 0;
    restart_requested_ = true;
    stop_disconnect_watchdog();
    stop_restart_kill_timer();
    if (restart_timer_id_ != 0) {
      g_source_remove(restart_timer_id_);
      restart_timer_id_ = 0;
    }
    reset_session();
    if (grace_ms == 0) {
      restart_kill_timer_id_ = g_idle_add(
          +[](gpointer data) -> gboolean {
            auto* self = static_cast<HostController*>(data);
            self->restart_kill_timer_id_ = 0;
            if (self->restart_requested_) {
              self->force_restart_beam();
            }
            return G_SOURCE_REMOVE;
          },
          this);
    } else {
      restart_kill_timer_id_ = g_timeout_add(
          grace_ms,
          +[](gpointer data) -> gboolean {
            auto* self = static_cast<HostController*>(data);
            self->restart_kill_timer_id_ = 0;
            if (self->restart_requested_) {
              self->force_restart_beam();
            }
            return G_SOURCE_REMOVE;
          },
          this);
    }
    return jsonutil::bool_node(true);
  }
  if (method == "system.set_permission_policy") {
    auto origin = jsonutil::object_get_string(p, "origin");
    if (!origin) throw HostError{-32602, "origin"};
    auto& map = permission_policy_[*origin];
    if (auto c = jsonutil::object_get_string(p, "camera")) map["camera"] = *c;
    if (auto m = jsonutil::object_get_string(p, "microphone")) map["microphone"] = *m;
    return jsonutil::bool_node(true);
  }

  throw HostError{-32601, "Method not found: " + method};
}

JsonNode* HostController::handle_test(const std::string& method, JsonNode* params, JsonNode* id,
                                      bool* async_reply) {
  *async_reply = false;
  if (method == "test.ping") {
    return jsonutil::rpc_ok(id, jsonutil::string_node("pong"));
  }
  if (method == "test.echo") {
    return jsonutil::rpc_ok(id, params ? json_node_copy(params) : jsonutil::null_node());
  }
  if (method == "test.capabilities") {
    JsonObject* caps = jsonutil::object_new();
    json_object_set_boolean_member(caps, "window", TRUE);
    json_object_set_boolean_member(caps, "webview", TRUE);
    json_object_set_boolean_member(caps, "menu", TRUE);
    json_object_set_boolean_member(caps, "tray", TRUE);
    json_object_set_boolean_member(caps, "notification", TRUE);
    json_object_set_boolean_member(caps, "permission", TRUE);
    json_object_set_boolean_member(caps, "media", TRUE);
    json_object_set_boolean_member(caps, "test_rpc", TRUE);
    JsonNode* n = json_node_alloc();
    json_node_init_object(n, caps);
    json_object_unref(caps);
    return jsonutil::rpc_ok(id, n);
  }
  if (method == "test.window.list") {
    std::vector<JsonNode*> items;
    for (auto& [_, w] : windows_) {
      JsonObject* o = jsonutil::object_new();
      json_object_set_string_member(o, "window_id", w->window_id().c_str());
      json_object_set_string_member(o, "webview_id", w->webview_id().c_str());
      const gchar* title = gtk_window_get_title(w->window());
      json_object_set_string_member(o, "title", title ? title : "");
      json_object_set_string_member(o, "url", w->current_url().c_str());
      JsonNode* n = json_node_alloc();
      json_node_init_object(n, o);
      json_object_unref(o);
      items.push_back(n);
    }
    return jsonutil::rpc_ok(id, jsonutil::array_node(items));
  }
  if (method == "test.tray.list") {
    std::vector<JsonNode*> items;
    for (auto& [tid, _] : trays_) {
      JsonObject* o = jsonutil::object_new();
      json_object_set_string_member(o, "tray_id", tid.c_str());
      JsonNode* n = json_node_alloc();
      json_node_init_object(n, o);
      json_object_unref(o);
      items.push_back(n);
    }
    return jsonutil::rpc_ok(id, jsonutil::array_node(items));
  }
  if (method == "test.session.reset") {
    reset_session();
    return jsonutil::rpc_ok(id, jsonutil::bool_node(true));
  }
  if (method == "test.webview.eval") {
    JsonObject* p = params_obj(params);
    auto wv = jsonutil::object_get_string(p, "webview_id");
    auto script = jsonutil::object_get_string(p, "script");
    if (!wv || !script) return jsonutil::rpc_error(id, -32002, "unknown webview");
    auto wit = webviews_.find(*wv);
    if (wit == webviews_.end()) return jsonutil::rpc_error(id, -32002, "unknown webview");
    auto it = windows_.find(wit->second);
    if (it == windows_.end()) return jsonutil::rpc_error(id, -32002, "unknown webview");
    *async_reply = true;
    JsonNode* id_keep = json_node_copy(id);
    it->second->eval_js(*script, [this, id_keep](JsonNode* result) {
      server_.send_node(jsonutil::rpc_ok(id_keep, result));
      json_node_free(id_keep);
    });
    return nullptr;
  }
  if (method == "test.permission.simulate") {
    JsonObject* p = params_obj(params);
    auto origin = jsonutil::object_get_string(p, "origin").value_or("http://127.0.0.1");
    auto type = jsonutil::object_get_string(p, "type").value_or("microphone");
    std::string wv;
    if (auto v = jsonutil::object_get_string(p, "webview_id"))
      wv = *v;
    else if (!windows_.empty())
      wv = windows_.begin()->second->webview_id();

    JsonObject* o = jsonutil::object_new();
    json_object_set_string_member(o, "origin", origin.c_str());
    json_object_set_string_member(o, "type", type.c_str());
    json_object_set_string_member(o, "webview_id", wv.c_str());
    JsonNode* req_params = json_node_alloc();
    json_node_init_object(req_params, o);
    json_object_unref(o);
    server_.request("permission.request", req_params, [](JsonNode*) {});
    return jsonutil::rpc_ok(id, jsonutil::bool_node(true));
  }
  if (method == "test.disconnect") {
    server_.close_connection();
    return jsonutil::rpc_ok(id, jsonutil::bool_node(true));
  }
  if (method == "test.crash") {
    _exit(2);
  }
  if (method == "test.notification.emit_click" || method == "test.notification.emit_dismiss") {
    const char* ev =
        method == "test.notification.emit_click" ? "event.notification.click"
                                                 : "event.notification.dismiss";
    JsonObject* p = params_obj(params);
    std::string nid = jsonutil::object_get_string(p, "notification_id").value_or("");
    JsonObject* o = jsonutil::object_new();
    json_object_set_string_member(o, "notification_id", nid.c_str());
    JsonNode* n = json_node_alloc();
    json_node_init_object(n, o);
    json_object_unref(o);
    server_.notify(ev, n);
    return jsonutil::rpc_ok(id, jsonutil::bool_node(true));
  }
  return jsonutil::rpc_error(id, -32601, "Unknown test method");
}
