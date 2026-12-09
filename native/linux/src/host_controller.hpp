#pragma once

#include "config.hpp"
#include "rpc_server.hpp"
#include "sni_tray.hpp"
#include "web_window.hpp"

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gtk/gtk.h>
#include <libnotify/notify.h>

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

struct HostError {
  int code;
  std::string message;
};

struct MenuEntry {
  GMenu* menu = nullptr;
  // action name -> onclick string
  std::map<std::string, std::string> onclicks;
  std::string action_group_name;
  GSimpleActionGroup* action_group = nullptr;
  std::vector<MenuItemModel> items;
};

struct TrayEntry {
  std::string icon_id;
  std::string menu_id;
  std::unique_ptr<SniTray> sni;
};

struct IconEntry {
  std::string path;
  std::vector<uint8_t> png;
  GdkPixbuf* pixbuf = nullptr;
};

struct NotificationEntry {
  std::string id;
  NotifyNotification* handle = nullptr;
  gulong closed_handler = 0;
  bool clicked = false;
  class HostController* host = nullptr;
};

class HostController {
 public:
  explicit HostController(HostConfig config);
  ~HostController();

  bool start();
  RpcServer& server() { return server_; }
  void activate_from_argv(const std::vector<std::string>& argv);
  void eval_rpc(const std::string& expr, std::function<void(bool ok, std::string inspect_or_err)> done);

 private:
  void client_disconnected();
  void reset_session();
  void spawn_beam(bool pass_launch_args = false);
  void terminate_beam_tree(bool force = true);
  void force_restart_beam();
  // Called from a glib child-watch source whenever BEAM exits.
  void beam_did_exit();
  // Schedule a delayed respawn via glib main-loop timer.
  void schedule_beam_respawn();
  void start_liveness_timer();
  void stop_liveness_timer();
  void stop_restart_kill_timer();
  void stop_disconnect_watchdog();
  void check_beam_liveness();
  bool beam_child_alive() const;
  bool clean_exit_expected() const;
  void mark_prepare_quit_window();
  void exit_host_clean();
  void maybe_respawn_beam_for_activate();
  std::string next_id(const std::string& prefix);

  void handle_request(JsonNode* id, const std::string& method, JsonNode* params,
                      RpcServer::ReplyFn reply);
  JsonNode* dispatch(const std::string& method, JsonNode* params);  // may throw HostError via optional
  bool dispatch_ok(const std::string& method, JsonNode* params, JsonNode** out_result,
                   int* err_code, std::string* err_msg);

  JsonNode* handle_test(const std::string& method, JsonNode* params, JsonNode* id,
                        bool* async_reply);

  WebWindow* require_window(JsonObject* params);
  WebWindow* require_web(JsonObject* params);
  GtkWindow* active_or_first_window() const;

  JsonNode* window_open(JsonObject* params);
  JsonNode* window_close(JsonObject* params);
  JsonNode* menu_create(JsonObject* params);
  JsonNode* menu_update(JsonObject* params);
  void build_menu_into(GMenu* menu, std::vector<MenuItemModel>* items_out, JsonNode* dom,
                       MenuEntry& entry, const std::string& menu_id);
  void append_menu_node(GMenu* menu, std::vector<MenuItemModel>* items_out, JsonNode* node,
                        MenuEntry& entry, const std::string& menu_id);
  JsonNode* tray_create(JsonObject* params);
  JsonNode* icon_create(JsonObject* params);
  JsonNode* notification_show(JsonObject* params);
  JsonNode* notification_close(JsonObject* params);
  void erase_notification(const std::string& id, bool close_banner = true);

  void dialog_choose_async(JsonObject* params, bool directories, JsonNode* id_copy,
                           RpcServer::ReplyFn reply);
  void dialog_prompt_async(JsonObject* params, JsonNode* id_copy, RpcServer::ReplyFn reply);

  void open_external(const std::string& url);
  void handle_permission(const std::string& origin, const std::string& type,
                         const std::string& webview_id, WebKitPermissionRequest* request);
  void wire_window(WebWindow* w);

  HostConfig config_;
  RpcServer server_;
  bool initialized_ = false;
  int id_counter_ = 0;
  std::map<std::string, std::unique_ptr<WebWindow>> windows_;
  std::map<std::string, std::string> webviews_;  // webview_id -> window_id
  std::map<std::string, MenuEntry> menus_;
  std::map<std::string, TrayEntry> trays_;
  std::map<std::string, IconEntry> icons_;
  std::map<std::string, std::shared_ptr<NotificationEntry>> notifications_;
  std::map<std::string, std::map<std::string, std::string>> permission_policy_;
  GPid beam_pid_ = 0;
  GtkApplication* app_ = nullptr;
  // Respawn bookkeeping (mirror of Swift HostController).
  gint64 expected_beam_exit_until_us_ = 0;
  bool quit_initiated_ = false;
  bool restart_requested_ = false;
  int beam_restart_attempts_ = 0;
  int startup_failures_ = 0;
  guint restart_timer_id_ = 0;
  guint restart_kill_timer_id_ = 0;
  guint disconnect_watchdog_timer_id_ = 0;
  guint liveness_timer_id_ = 0;
  guint beam_watch_id_ = 0;
  static constexpr guint kLivenessIntervalMs = 1000;
  static constexpr gint64 kPrepareQuitWindowUs = 3 * G_TIME_SPAN_SECOND;
  static constexpr guint kDefaultRestartGraceMs = 500;
  static constexpr guint kMaxRestartGraceMs = 5000;
  static constexpr guint kDisconnectWatchdogMs = 3000;
};
