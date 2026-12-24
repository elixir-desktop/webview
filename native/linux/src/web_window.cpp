#include "web_window.hpp"

#include "json_util.hpp"

#include <cstdio>

namespace {

std::string permission_type_name(WebKitPermissionRequest* request) {
  if (WEBKIT_IS_USER_MEDIA_PERMISSION_REQUEST(request)) {
    auto* um = WEBKIT_USER_MEDIA_PERMISSION_REQUEST(request);
    // Prefer display/camera/microphone according to device flags.
#if WEBKIT_CHECK_VERSION(2, 30, 0)
    if (webkit_user_media_permission_is_for_display_device(um)) return "screen";
#endif
    if (webkit_user_media_permission_is_for_video_device(um)) return "camera";
    if (webkit_user_media_permission_is_for_audio_device(um)) return "microphone";
    return "microphone";
  }
  if (WEBKIT_IS_DEVICE_INFO_PERMISSION_REQUEST(request)) return "microphone";
  return "microphone";
}

void set_bool_setting_if_supported(WebKitSettings* settings, const char* prop, gboolean value) {
  if (g_object_class_find_property(G_OBJECT_GET_CLASS(settings), prop)) {
    g_object_set(settings, prop, value, nullptr);
  }
}

// Parse scheme://host[:port] without GUri (which requires GLib >= 2.66; Ubuntu 20.04 has 2.64).
std::string origin_from_webview(WebKitWebView* view) {
  const gchar* raw = webkit_web_view_get_uri(view);
  if (!raw || !*raw) return "http://127.0.0.1";
  std::string uri(raw);
  auto sep = uri.find("://");
  if (sep == std::string::npos || sep == 0) return uri;
  auto host_start = sep + 3;
  auto path_start = uri.find_first_of("/?#", host_start);
  std::string authority =
      (path_start == std::string::npos) ? uri.substr(host_start)
                                        : uri.substr(host_start, path_start - host_start);
  if (authority.empty()) return uri.substr(0, sep + 3);
  auto at = authority.rfind('@');
  if (at != std::string::npos) authority = authority.substr(at + 1);
  return uri.substr(0, sep) + "://" + authority;
}

JsonNode* jsc_value_to_json(JSCValue* value, GError* err) {
  if (err) {
    JsonObject* o = jsonutil::object_new();
    json_object_set_string_member(o, "error", err->message);
    JsonNode* out = json_node_alloc();
    json_node_init_object(out, o);
    json_object_unref(o);
    return out;
  }
  if (!value || jsc_value_is_undefined(value) || jsc_value_is_null(value)) {
    return jsonutil::null_node();
  }
  if (jsc_value_is_string(value)) {
    gchar* s = jsc_value_to_string(value);
    JsonNode* out = jsonutil::string_node(s ? s : "");
    g_free(s);
    return out;
  }
  if (jsc_value_is_boolean(value)) {
    return jsonutil::bool_node(jsc_value_to_boolean(value));
  }
  if (jsc_value_is_number(value)) {
    return jsonutil::double_node(jsc_value_to_double(value));
  }
  gchar* s = jsc_value_to_string(value);
  JsonNode* out = jsonutil::string_node(s ? s : "");
  g_free(s);
  return out;
}

}  // namespace

WebWindow::WebWindow(const std::string& window_id, const std::string& webview_id,
                     const std::string& title, int width, int height)
    : window_id_(window_id), webview_id_(webview_id) {
#ifdef EDW_GTK3
  window_ = GTK_WINDOW(gtk_window_new(GTK_WINDOW_TOPLEVEL));
  gtk_window_set_title(window_, title.c_str());
  gtk_window_set_default_size(window_, width, height);

  root_ = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));
  gtk_container_add(GTK_CONTAINER(window_), GTK_WIDGET(root_));
  gtk_widget_show(GTK_WIDGET(root_));

  create_webview();

  g_signal_connect(
      window_, "delete-event", G_CALLBACK(+[](GtkWidget*, GdkEvent*, gpointer user) -> gboolean {
        auto* self = static_cast<WebWindow*>(user);
        if (self->on_close_) self->on_close_(self->window_id_);
        return TRUE;  // veto
      }),
      this);
#else
  window_ = GTK_WINDOW(gtk_window_new());
  gtk_window_set_title(window_, title.c_str());
  gtk_window_set_default_size(window_, width, height);

  root_ = GTK_BOX(gtk_box_new(GTK_ORIENTATION_VERTICAL, 0));
  gtk_window_set_child(window_, GTK_WIDGET(root_));

  create_webview();

  g_signal_connect(
      window_, "close-request", G_CALLBACK(+[](GtkWindow*, gpointer user) -> gboolean {
        auto* self = static_cast<WebWindow*>(user);
        if (self->on_close_) self->on_close_(self->window_id_);
        return TRUE;  // veto
      }),
      this);
#endif

  g_signal_connect(window_, "notify::is-active",
                   G_CALLBACK(+[](GObject* obj, GParamSpec*, gpointer user) {
                     auto* self = static_cast<WebWindow*>(user);
                     gboolean active = FALSE;
                     g_object_get(obj, "is-active", &active, nullptr);
                     if (self->on_focus_) self->on_focus_(self->window_id_, active);
                   }),
                   this);
}

WebWindow::~WebWindow() {
  if (window_) {
#ifdef EDW_GTK3
    gtk_widget_destroy(GTK_WIDGET(window_));
#else
    gtk_window_destroy(window_);
#endif
    window_ = nullptr;
    webview_ = nullptr;
    root_ = nullptr;
    menubar_ = nullptr;
  }
}

void WebWindow::create_webview() {
  webview_ = WEBKIT_WEB_VIEW(webkit_web_view_new());
  WebKitSettings* settings = webkit_web_view_get_settings(webview_);
  // Avoid GPU/compositor crashes under Xvfb / CI.
  webkit_settings_set_hardware_acceleration_policy(settings,
                                                   WEBKIT_HARDWARE_ACCELERATION_POLICY_NEVER);
  // Enable WebRTC and getUserMedia for in-app calling (CallLive).
  set_bool_setting_if_supported(settings, "enable-webrtc", TRUE);
  set_bool_setting_if_supported(settings, "enable-media-stream", TRUE);
  set_bool_setting_if_supported(settings, "media-playback-requires-user-gesture", FALSE);
#ifdef EDW_GTK3
  gtk_box_pack_end(root_, GTK_WIDGET(webview_), TRUE, TRUE, 0);
  gtk_widget_show(GTK_WIDGET(webview_));
#else
  gtk_widget_set_hexpand(GTK_WIDGET(webview_), TRUE);
  gtk_widget_set_vexpand(GTK_WIDGET(webview_), TRUE);
  gtk_box_append(root_, GTK_WIDGET(webview_));
#endif
  attach_webview_signals();
}

void WebWindow::attach_webview_signals() {
  g_signal_connect(webview_, "create",
                   G_CALLBACK(+[](WebKitWebView*, WebKitNavigationAction* action,
                                  gpointer user) -> GtkWidget* {
                     auto* self = static_cast<WebWindow*>(user);
                     WebKitURIRequest* req = webkit_navigation_action_get_request(action);
                     const gchar* uri = req ? webkit_uri_request_get_uri(req) : nullptr;
                     if (uri && self->on_new_window_) {
                       self->on_new_window_(self->webview_id_, uri);
                     }
                     return nullptr;
                   }),
                   this);

  g_signal_connect(webview_, "permission-request",
                   G_CALLBACK(+[](WebKitWebView* view, WebKitPermissionRequest* request,
                                  gpointer user) -> gboolean {
                     auto* self = static_cast<WebWindow*>(user);
                     if (!self->on_permission_) return FALSE;
                     auto type = permission_type_name(request);
                     auto origin = origin_from_webview(view);
                     g_object_ref(request);
                     self->on_permission_(origin, type, self->webview_id_, request);
                     return TRUE;
                   }),
                   this);

  g_signal_connect(webview_, "load-changed",
                   G_CALLBACK(+[](WebKitWebView* view, WebKitLoadEvent event, gpointer user) {
                     if (event != WEBKIT_LOAD_FINISHED) return;
                     auto* self = static_cast<WebWindow*>(user);
                     const gchar* uri = webkit_web_view_get_uri(view);
                     if (self->on_nav_) self->on_nav_(self->webview_id_, uri ? uri : "", false, "");
                   }),
                   this);

  g_signal_connect(webview_, "load-failed",
                   G_CALLBACK(+[](WebKitWebView*, WebKitLoadEvent, gchar*, GError* error,
                                  gpointer user) -> gboolean {
                     auto* self = static_cast<WebWindow*>(user);
                     if (self->on_nav_) {
                       self->on_nav_(self->webview_id_, "", true,
                                     error ? error->message : "load failed");
                     }
                     return FALSE;
                   }),
                   this);

  g_signal_connect(webview_, "context-menu",
                   G_CALLBACK(+[](WebKitWebView*, WebKitContextMenu*, WebKitHitTestResult*,
                                  gpointer user) -> gboolean {
                     auto* self = static_cast<WebWindow*>(user);
                     return self->context_menu_enabled_ ? FALSE : TRUE;
                   }),
                   this);

  g_signal_connect(webview_, "decide-policy",
                   G_CALLBACK(+[](WebKitWebView*, WebKitPolicyDecision* decision,
                                  WebKitPolicyDecisionType type, gpointer user) -> gboolean {
                     if (type != WEBKIT_POLICY_DECISION_TYPE_NEW_WINDOW_ACTION) return FALSE;
                     auto* self = static_cast<WebWindow*>(user);
                     auto* nav = WEBKIT_NAVIGATION_POLICY_DECISION(decision);
                     WebKitNavigationAction* action =
                         webkit_navigation_policy_decision_get_navigation_action(nav);
                     WebKitURIRequest* req = webkit_navigation_action_get_request(action);
                     const gchar* uri = req ? webkit_uri_request_get_uri(req) : nullptr;
                     if (uri && self->on_new_window_) self->on_new_window_(self->webview_id_, uri);
                     webkit_policy_decision_ignore(decision);
                     return TRUE;
                   }),
                   this);
}

void WebWindow::set_handlers(CloseHandler on_close, FocusHandler on_focus,
                             NewWindowHandler on_new_window, NavHandler on_nav,
                             PermissionHandler on_permission) {
  on_close_ = std::move(on_close);
  on_focus_ = std::move(on_focus);
  on_new_window_ = std::move(on_new_window);
  on_nav_ = std::move(on_nav);
  on_permission_ = std::move(on_permission);
}

void WebWindow::load_url(const std::string& url) {
  last_url_ = url;
  webkit_web_view_load_uri(webview_, url.c_str());
}

void WebWindow::reload() { webkit_web_view_reload(webview_); }

std::string WebWindow::current_url() const {
  const gchar* uri = webkit_web_view_get_uri(webview_);
  if (uri && *uri) return uri;
  return last_url_.value_or("");
}

std::string WebWindow::rebuild(const std::string& new_webview_id) {
  if (webview_) {
#ifdef EDW_GTK3
    gtk_container_remove(GTK_CONTAINER(root_), GTK_WIDGET(webview_));
#else
    gtk_box_remove(root_, GTK_WIDGET(webview_));
#endif
    webview_ = nullptr;
  }
  webview_id_ = new_webview_id;
  create_webview();
  if (last_url_) webkit_web_view_load_uri(webview_, last_url_->c_str());
  return webview_id_;
}

void WebWindow::set_context_menu_enabled(bool enabled) { context_menu_enabled_ = enabled; }

void WebWindow::set_title(const std::string& title) { gtk_window_set_title(window_, title.c_str()); }

void WebWindow::set_min_size(int width, int height) {
  gtk_widget_set_size_request(GTK_WIDGET(window_), width, height);
}

void WebWindow::show() {
#ifdef EDW_GTK3
  gtk_widget_show_all(GTK_WIDGET(window_));
#endif
  gtk_window_present(window_);
}

void WebWindow::hide() {
#ifdef EDW_GTK3
  gtk_widget_hide(GTK_WIDGET(window_));
#else
  gtk_widget_set_visible(GTK_WIDGET(window_), FALSE);
#endif
}

void WebWindow::raise() {
#ifdef EDW_GTK3
  gtk_widget_show_all(GTK_WIDGET(window_));
#endif
  gtk_window_present(window_);
}

void WebWindow::iconize(bool iconize) {
#ifdef EDW_GTK3
  if (iconize) {
    gtk_window_iconify(window_);
  } else {
    gtk_window_deiconify(window_);
  }
#else
  if (iconize) {
    gtk_window_minimize(window_);
  } else {
    gtk_window_unminimize(window_);
  }
#endif
}

bool WebWindow::shown() const { return gtk_widget_get_visible(GTK_WIDGET(window_)); }

bool WebWindow::active() const { return gtk_window_is_active(window_); }

void WebWindow::set_icon(GdkPixbuf* pixbuf) {
  if (!pixbuf) return;
#ifdef EDW_GTK3
  gtk_window_set_icon(window_, pixbuf);
#else
  // GTK4 derives window icons from the desktop entry matching g_get_prgname().
  (void)pixbuf;
#endif
}

void WebWindow::set_menubar(const std::string& menu_id, GMenuModel* model) {
  menubar_menu_id_ = menu_id;
  if (menubar_) {
#ifdef EDW_GTK3
    gtk_container_remove(GTK_CONTAINER(root_), menubar_);
#else
    gtk_box_remove(root_, GTK_WIDGET(menubar_));
#endif
    menubar_ = nullptr;
  }
  if (!model) return;
#ifdef EDW_GTK3
  menubar_ = gtk_menu_bar_new_from_model(model);
  gtk_box_pack_start(root_, menubar_, FALSE, FALSE, 0);
  gtk_widget_show_all(menubar_);
#else
  menubar_ = GTK_POPOVER_MENU_BAR(gtk_popover_menu_bar_new_from_model(model));
  gtk_box_prepend(root_, GTK_WIDGET(menubar_));
#endif
}

void WebWindow::eval_js(const std::string& script, std::function<void(JsonNode*)> cb) {
  struct EvalCtx {
    std::function<void(JsonNode*)> cb;
  };
  auto* ctx = new EvalCtx{std::move(cb)};
#ifdef EDW_GTK3
  webkit_web_view_run_javascript(
      webview_, script.c_str(), nullptr,
      +[](GObject* source, GAsyncResult* res, gpointer user_data) {
        auto* ctx = static_cast<EvalCtx*>(user_data);
        GError* err = nullptr;
        WebKitJavascriptResult* js_res =
            webkit_web_view_run_javascript_finish(WEBKIT_WEB_VIEW(source), res, &err);
        JSCValue* value = js_res ? webkit_javascript_result_get_js_value(js_res) : nullptr;
        JsonNode* out = jsc_value_to_json(value, err);
        if (err) g_error_free(err);
        if (js_res) webkit_javascript_result_unref(js_res);
        ctx->cb(out);
        delete ctx;
      },
      ctx);
#else
  webkit_web_view_evaluate_javascript(
      webview_, script.c_str(), -1, nullptr, nullptr, nullptr,
      +[](GObject* source, GAsyncResult* res, gpointer user_data) {
        auto* ctx = static_cast<EvalCtx*>(user_data);
        GError* err = nullptr;
        JSCValue* value =
            webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(source), res, &err);
        JsonNode* out = jsc_value_to_json(value, err);
        if (err) g_error_free(err);
        if (value) g_object_unref(value);
        ctx->cb(out);
        delete ctx;
      },
      ctx);
#endif
}
