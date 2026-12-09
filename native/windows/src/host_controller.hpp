#pragma once

#include "win_prefix.hpp"
#include "config.hpp"
#include "rpc_server.hpp"
#include "splash_window.hpp"
#include "web_window.hpp"

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

struct HostError {
  int code;
  std::string message;
};

struct MenuEntry {
  HMENU menu = nullptr;
  std::map<UINT, std::string> onclicks;  // command id -> onclick
};

struct TrayEntry {
  std::string icon_id;
  std::string menu_id;
  NOTIFYICONDATAW nid{};
  bool registered = false;
};

struct IconEntry {
  HICON icon = nullptr;
};

class HostController {
 public:
  explicit HostController(HostConfig config);
  ~HostController();

  bool start();
  RpcServer& server() { return server_; }
  HWND hwnd() const { return hwnd_; }
  void activate_from_argv(const std::vector<std::string>& argv);
  void eval_rpc(const std::string& expr, std::function<void(bool ok, std::string inspect_or_err)> done);

  static LRESULT CALLBACK HostWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
  static constexpr UINT WM_EDW_REQUEST = WM_APP + 10;
  static constexpr UINT WM_EDW_DISCONNECT = WM_APP + 11;
  static constexpr UINT WM_EDW_TRAY = WM_APP + 12;
  static constexpr UINT WM_EDW_BEAM_EXIT = WM_APP + 13;
  static constexpr UINT WM_EDW_RESPAWN = WM_APP + 14;
  static constexpr UINT WM_EDW_INSTANCE_ACTIVATE = WM_APP + 15;
  static constexpr UINT WM_EDW_INSTANCE_EVAL = WM_APP + 16;
  static constexpr UINT WM_EDW_FORCE_RESTART = WM_APP + 17;

 private:
  void client_disconnected();
  void reset_session();
  void spawn_beam(const wchar_t* splash_status = L"Starting app");
  void terminate_beam_tree();
  void force_restart_beam();
  void beam_did_exit();
  void schedule_beam_respawn();
  void watch_beam_process();
  void clear_beam_watch();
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

  void handle_request(jsonutil::Json id, const std::string& method, jsonutil::Json params,
                      RpcServer::ReplyFn reply);
  jsonutil::Json dispatch(const std::string& method, const jsonutil::Json& params);
  bool dispatch_ok(const std::string& method, const jsonutil::Json& params, jsonutil::Json* out_result,
                   int* err_code, std::string* err_msg);

  jsonutil::Json handle_test(const std::string& method, const jsonutil::Json& params,
                             const jsonutil::Json& id, bool* async_reply, RpcServer::ReplyFn reply);

  WebWindow* require_window(const jsonutil::Json& params);
  WebWindow* require_web(const jsonutil::Json& params);

  jsonutil::Json window_open(const jsonutil::Json& params);
  jsonutil::Json window_close(const jsonutil::Json& params);
  jsonutil::Json menu_create(const jsonutil::Json& params);
  jsonutil::Json menu_update(const jsonutil::Json& params);
  void build_menu_into(HMENU menu, const jsonutil::Json& dom, MenuEntry& entry);
  void append_menu_node(HMENU menu, const jsonutil::Json& node, MenuEntry& entry);
  jsonutil::Json tray_create(const jsonutil::Json& params);
  jsonutil::Json icon_create(const jsonutil::Json& params);
  jsonutil::Json notification_show(const jsonutil::Json& params);
  jsonutil::Json notification_close(const jsonutil::Json& params);
  void update_tray_icon(TrayEntry& tray);
  void destroy_menu_entry(MenuEntry& entry);

  jsonutil::Json dialog_choose(const jsonutil::Json& params, bool directories);
  jsonutil::Json dialog_prompt(const jsonutil::Json& params);

  void open_external(const std::string& url);
  void handle_permission(const std::string& origin, const std::string& type,
                         const std::string& webview_id,
                         ICoreWebView2PermissionRequestedEventArgs* args);
  void wire_window(WebWindow* w);
  LRESULT on_host_message(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
  bool on_menu_command(UINT cmd);

  bool splash_enabled() const;
  std::optional<std::wstring> resolved_splash_icon_path() const;
  void show_splash(const wchar_t* status);
  void set_splash_status(const wchar_t* status);
  void dismiss_splash();

  HostConfig config_;
  RpcServer server_;
  HWND hwnd_ = nullptr;
  SplashWindow splash_;
  bool initialized_ = false;
  bool quit_initiated_ = false;
  bool restart_requested_ = false;
  uintptr_t restart_token_ = 0;
  // Tick count deadline for system.prepare_quit (0 = no window).
  ULONGLONG expected_beam_exit_until_ = 0;
  int id_counter_ = 0;
  int beam_restart_attempts_ = 0;
  int startup_failures_ = 0;
  UINT next_menu_cmd_ = 1000;
  UINT_PTR respawn_timer_id_ = 0;
  UINT_PTR liveness_timer_id_ = 0;
  UINT_PTR restart_kill_timer_id_ = 0;
  UINT_PTR disconnect_watchdog_timer_id_ = 0;
  static constexpr UINT_PTR kRespawnTimerId = 1;
  static constexpr UINT_PTR kLivenessTimerId = 2;
  static constexpr UINT_PTR kRestartKillTimerId = 3;
  static constexpr UINT_PTR kDisconnectWatchdogTimerId = 4;
  static constexpr DWORD kLivenessIntervalMs = 1000;
  static constexpr ULONGLONG kPrepareQuitWindowMs = 3000;
  static constexpr UINT kDefaultRestartGraceMs = 500;
  static constexpr UINT kMaxRestartGraceMs = 5000;
  static constexpr UINT kDisconnectWatchdogMs = 3000;
  std::map<std::string, std::unique_ptr<WebWindow>> windows_;
  std::map<std::string, std::string> webviews_;
  std::map<std::string, MenuEntry> menus_;
  std::map<std::string, TrayEntry> trays_;
  std::map<std::string, IconEntry> icons_;
  std::map<std::string, std::map<std::string, std::string>> permission_policy_;
  HANDLE beam_process_ = nullptr;
  HANDLE beam_job_ = nullptr;
  HANDLE beam_wait_ = nullptr;
  bool forwarded_launch_args_ = false;
};
