#include "sni_tray.hpp"

#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cstring>

namespace {

std::atomic<uint64_t> g_sni_seq{0};

const char* kSniIntrospectionXml = R"XML(
<node>
  <interface name="org.kde.StatusNotifierItem">
    <property name="Category" type="s" access="read"/>
    <property name="Id" type="s" access="read"/>
    <property name="Title" type="s" access="read"/>
    <property name="Status" type="s" access="read"/>
    <property name="WindowId" type="i" access="read"/>
    <property name="IconThemePath" type="s" access="read"/>
    <property name="Menu" type="o" access="read"/>
    <property name="ItemIsMenu" type="b" access="read"/>
    <property name="IconName" type="s" access="read"/>
    <property name="IconPixmap" type="a(iiay)" access="read"/>
    <property name="OverlayIconName" type="s" access="read"/>
    <property name="OverlayIconPixmap" type="a(iiay)" access="read"/>
    <property name="AttentionIconName" type="s" access="read"/>
    <property name="AttentionIconPixmap" type="a(iiay)" access="read"/>
    <property name="ToolTip" type="(sa(iiay)ss)" access="read"/>
    <method name="ContextMenu">
      <arg name="x" type="i" direction="in"/>
      <arg name="y" type="i" direction="in"/>
    </method>
    <method name="Activate">
      <arg name="x" type="i" direction="in"/>
      <arg name="y" type="i" direction="in"/>
    </method>
    <method name="SecondaryActivate">
      <arg name="x" type="i" direction="in"/>
      <arg name="y" type="i" direction="in"/>
    </method>
    <method name="Scroll">
      <arg name="delta" type="i" direction="in"/>
      <arg name="orientation" type="s" direction="in"/>
    </method>
    <signal name="NewTitle"/>
    <signal name="NewIcon"/>
    <signal name="NewAttentionIcon"/>
    <signal name="NewOverlayIcon"/>
    <signal name="NewMenu"/>
    <signal name="NewToolTip"/>
    <signal name="NewStatus">
      <arg name="status" type="s"/>
    </signal>
  </interface>
</node>
)XML";

const char* kMenuIntrospectionXml = R"XML(
<node>
  <interface name="com.canonical.dbusmenu">
    <property name="Version" type="u" access="read"/>
    <property name="Status" type="s" access="read"/>
    <property name="TextDirection" type="s" access="read"/>
    <property name="IconThemePath" type="as" access="read"/>
    <method name="GetProperty">
      <arg name="id" type="i" direction="in"/>
      <arg name="property" type="s" direction="in"/>
      <arg name="value" type="v" direction="out"/>
    </method>
    <method name="GetLayout">
      <arg name="parentId" type="i" direction="in"/>
      <arg name="recursionDepth" type="i" direction="in"/>
      <arg name="propertyNames" type="as" direction="in"/>
      <arg name="revision" type="u" direction="out"/>
      <arg name="item" type="(ia{sv}av)" direction="out"/>
    </method>
    <method name="GetGroupProperties">
      <arg name="ids" type="ai" direction="in"/>
      <arg name="propertyNames" type="as" direction="in"/>
      <arg name="properties" type="a(ia{sv})" direction="out"/>
    </method>
    <method name="Event">
      <arg name="id" type="i" direction="in"/>
      <arg name="eventId" type="s" direction="in"/>
      <arg name="data" type="v" direction="in"/>
      <arg name="timestamp" type="u" direction="in"/>
    </method>
    <method name="EventGroup">
      <arg name="events" type="a(isvu)" direction="in"/>
      <arg name="idErrors" type="ai" direction="out"/>
    </method>
    <method name="AboutToShow">
      <arg name="id" type="i" direction="in"/>
      <arg name="needUpdate" type="b" direction="out"/>
    </method>
    <method name="AboutToShowGroup">
      <arg name="ids" type="ai" direction="in"/>
      <arg name="updatesNeeded" type="ai" direction="out"/>
      <arg name="idErrors" type="ai" direction="out"/>
    </method>
    <signal name="ItemsPropertiesUpdated">
      <arg name="updatedProps" type="a(ia{sv})"/>
      <arg name="removedProps" type="a(ias)"/>
    </signal>
    <signal name="LayoutUpdated">
      <arg name="revision" type="u"/>
      <arg name="parent" type="i"/>
    </signal>
  </interface>
</node>
)XML";

GDBusNodeInfo* sni_node_info() {
  static GDBusNodeInfo* info = g_dbus_node_info_new_for_xml(kSniIntrospectionXml, nullptr);
  return info;
}

GDBusNodeInfo* menu_node_info() {
  static GDBusNodeInfo* info = g_dbus_node_info_new_for_xml(kMenuIntrospectionXml, nullptr);
  return info;
}

bool wants_prop(const std::vector<std::string>& filter, const char* name) {
  if (filter.empty()) return true;
  return std::find(filter.begin(), filter.end(), name) != filter.end();
}

void assign_ids_and_index(MenuItemModel& node, int32_t& next_id,
                          std::map<int32_t, std::string>& onclicks) {
  if (node.id != 0 && !node.onclick.empty()) {
    onclicks[node.id] = node.onclick;
  }
  for (auto& child : node.children) {
    child.id = next_id++;
    assign_ids_and_index(child, next_id, onclicks);
  }
}

const MenuItemModel* find_node_rec(const MenuItemModel& node, int32_t id) {
  if (node.id == id) return &node;
  for (const auto& child : node.children) {
    if (auto* found = find_node_rec(child, id)) return found;
  }
  return nullptr;
}

std::vector<std::string> strv_from_variant(GVariant* v) {
  std::vector<std::string> out;
  if (!v) return out;
  GVariantIter iter;
  const gchar* s = nullptr;
  g_variant_iter_init(&iter, v);
  while (g_variant_iter_next(&iter, "&s", &s)) {
    if (s) out.emplace_back(s);
  }
  return out;
}

}  // namespace

SniTray::SniTray(std::string tray_id, std::string app_id, TrayClickFn on_tray_click,
                 MenuClickFn on_menu_click)
    : tray_id_(std::move(tray_id)),
      app_id_(app_id.empty() ? tray_id_ : std::move(app_id)),
      on_tray_click_(std::move(on_tray_click)),
      on_menu_click_(std::move(on_menu_click)),
      alive_(std::make_shared<bool>(true)) {
  root_menu_.id = 0;
  uint64_t seq = ++g_sni_seq;
  bus_name_ =
      "org.kde.StatusNotifierItem-" + std::to_string(static_cast<long>(getpid())) + "-" +
      std::to_string(seq);

  // Gracefully degrade to an in-memory tray when no D-Bus session bus exists.
  GError* err = nullptr;
  GDBusConnection* probe = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
  if (!probe) {
    if (err) g_error_free(err);
    return;
  }
  g_object_unref(probe);

  bus_owner_id_ = g_bus_own_name(
      G_BUS_TYPE_SESSION, bus_name_.c_str(), G_BUS_NAME_OWNER_FLAGS_NONE, &SniTray::on_bus_acquired,
      &SniTray::on_name_acquired, &SniTray::on_name_lost, this, nullptr);

  watcher_id_ = g_bus_watch_name(G_BUS_TYPE_SESSION, "org.kde.StatusNotifierWatcher",
                                 G_BUS_NAME_WATCHER_FLAGS_NONE, &SniTray::on_watcher_appeared,
                                 &SniTray::on_watcher_vanished, this, nullptr);
}

SniTray::~SniTray() {
  *alive_ = false;
  if (watcher_id_ != 0) {
    g_bus_unwatch_name(watcher_id_);
    watcher_id_ = 0;
  }
  if (conn_) {
    if (sni_reg_id_ != 0) {
      g_dbus_connection_unregister_object(conn_, sni_reg_id_);
      sni_reg_id_ = 0;
    }
    if (menu_reg_id_ != 0) {
      g_dbus_connection_unregister_object(conn_, menu_reg_id_);
      menu_reg_id_ = 0;
    }
    g_object_unref(conn_);
    conn_ = nullptr;
  }
  if (bus_owner_id_ != 0) {
    g_bus_unown_name(bus_owner_id_);
    bus_owner_id_ = 0;
  }
  if (pixbuf_) {
    g_object_unref(pixbuf_);
    pixbuf_ = nullptr;
  }
}

void SniTray::set_icon(GdkPixbuf* pixbuf) {
  if (pixbuf_) {
    g_object_unref(pixbuf_);
    pixbuf_ = nullptr;
  }
  if (pixbuf) {
    pixbuf_ = GDK_PIXBUF(g_object_ref(pixbuf));
  }
  emit_sni_signal("NewIcon");
}

void SniTray::set_menu(std::string menu_id, const std::vector<MenuItemModel>& items) {
  bool had_menu = !menu_id_.empty();
  menu_id_ = std::move(menu_id);
  root_menu_.id = 0;
  root_menu_.children = items;
  rebuild_menu_index();
  menu_revision_++;
  emit_layout_updated();
  if (had_menu != !menu_id_.empty()) {
    emit_menu_properties_changed();
  }
}

void SniTray::rebuild_menu_index() {
  item_onclicks_.clear();
  int32_t next_id = 1;
  assign_ids_and_index(root_menu_, next_id, item_onclicks_);
}

const MenuItemModel* SniTray::find_menu_node(int32_t id) const {
  return find_node_rec(root_menu_, id);
}

void SniTray::emit_sni_signal(const char* name) {
  if (!conn_ || sni_reg_id_ == 0) return;
  g_dbus_connection_emit_signal(conn_, nullptr, "/StatusNotifierItem",
                                "org.kde.StatusNotifierItem", name, nullptr, nullptr);
}

void SniTray::emit_layout_updated() {
  if (!conn_ || menu_reg_id_ == 0) return;
  g_dbus_connection_emit_signal(conn_, nullptr, "/MenuBar", "com.canonical.dbusmenu",
                                "LayoutUpdated", g_variant_new("(ui)", menu_revision_, 0),
                                nullptr);
}

void SniTray::emit_menu_properties_changed() {
  if (!conn_ || sni_reg_id_ == 0) return;
  GVariantBuilder changed;
  g_variant_builder_init(&changed, G_VARIANT_TYPE("a{sv}"));
  g_variant_builder_add(&changed, "{sv}", "ItemIsMenu",
                        g_variant_new_boolean(!menu_id_.empty()));
  g_variant_builder_add(
      &changed, "{sv}", "Menu",
      g_variant_new_object_path(menu_id_.empty() ? "/NO_DBUSMENU" : "/MenuBar"));
  GVariantBuilder invalidated;
  g_variant_builder_init(&invalidated, G_VARIANT_TYPE("as"));
  g_dbus_connection_emit_signal(
      conn_, nullptr, "/StatusNotifierItem", "org.freedesktop.DBus.Properties",
      "PropertiesChanged",
      g_variant_new("(s@a{sv}@as)", "org.kde.StatusNotifierItem",
                    g_variant_builder_end(&changed), g_variant_builder_end(&invalidated)),
      nullptr);
}

void SniTray::register_with_watcher() {
  if (!conn_ || !name_acquired_ || !watcher_present_) return;
  auto* alive = new std::shared_ptr<bool>(alive_);
  g_dbus_connection_call(
      conn_, "org.kde.StatusNotifierWatcher", "/StatusNotifierWatcher",
      "org.kde.StatusNotifierWatcher", "RegisterStatusNotifierItem",
      g_variant_new("(s)", bus_name_.c_str()), nullptr, G_DBUS_CALL_FLAGS_NONE, -1, nullptr,
      +[](GObject* source, GAsyncResult* res, gpointer user_data) {
        auto* alive_ptr = static_cast<std::shared_ptr<bool>*>(user_data);
        GError* err = nullptr;
        GVariant* ret = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), res, &err);
        if (ret) g_variant_unref(ret);
        if (err) g_error_free(err);
        delete alive_ptr;
      },
      alive);
}

void SniTray::on_bus_acquired(GDBusConnection* conn, const gchar*, gpointer user_data) {
  auto* self = static_cast<SniTray*>(user_data);
  if (self->conn_) g_object_unref(self->conn_);
  self->conn_ = G_OBJECT(conn) ? G_DBUS_CONNECTION(g_object_ref(conn)) : nullptr;
  if (!self->conn_) return;

  static const GDBusInterfaceVTable sni_vtable = {&SniTray::sni_method_call,
                                                  &SniTray::sni_get_property, nullptr, {nullptr}};
  static const GDBusInterfaceVTable menu_vtable = {&SniTray::menu_method_call,
                                                   &SniTray::menu_get_property, nullptr, {nullptr}};

  GDBusNodeInfo* sni_info = sni_node_info();
  if (sni_info && sni_info->interfaces && sni_info->interfaces[0]) {
    self->sni_reg_id_ = g_dbus_connection_register_object(
        self->conn_, "/StatusNotifierItem", sni_info->interfaces[0], &sni_vtable, self, nullptr,
        nullptr);
  }
  GDBusNodeInfo* menu_info = menu_node_info();
  if (menu_info && menu_info->interfaces && menu_info->interfaces[0]) {
    self->menu_reg_id_ = g_dbus_connection_register_object(
        self->conn_, "/MenuBar", menu_info->interfaces[0], &menu_vtable, self, nullptr, nullptr);
  }
}

void SniTray::on_name_acquired(GDBusConnection*, const gchar*, gpointer user_data) {
  auto* self = static_cast<SniTray*>(user_data);
  self->name_acquired_ = true;
  self->register_with_watcher();
}

void SniTray::on_name_lost(GDBusConnection*, const gchar*, gpointer user_data) {
  auto* self = static_cast<SniTray*>(user_data);
  self->name_acquired_ = false;
}

void SniTray::on_watcher_appeared(GDBusConnection*, const gchar*, const gchar*, gpointer user_data) {
  auto* self = static_cast<SniTray*>(user_data);
  self->watcher_present_ = true;
  self->register_with_watcher();
}

void SniTray::on_watcher_vanished(GDBusConnection*, const gchar*, gpointer user_data) {
  auto* self = static_cast<SniTray*>(user_data);
  self->watcher_present_ = false;
}

void SniTray::sni_method_call(GDBusConnection*, const gchar*, const gchar*, const gchar*,
                              const gchar* method_name, GVariant*,
                              GDBusMethodInvocation* invocation, gpointer user_data) {
  auto* self = static_cast<SniTray*>(user_data);
  if (g_strcmp0(method_name, "Activate") == 0) {
    if (self->on_tray_click_) self->on_tray_click_(self->tray_id_);
  }
  g_dbus_method_invocation_return_value(invocation, nullptr);
}

GVariant* SniTray::build_icon_pixmap_variant() const {
  GVariantBuilder builder;
  g_variant_builder_init(&builder, G_VARIANT_TYPE("a(iiay)"));
  if (!pixbuf_) {
    return g_variant_builder_end(&builder);
  }

  GdkPixbuf* scaled = pixbuf_;
  bool unref_scaled = false;
  int w = gdk_pixbuf_get_width(pixbuf_);
  int h = gdk_pixbuf_get_height(pixbuf_);
  if (w > 22 || h > 22) {
    scaled = gdk_pixbuf_scale_simple(pixbuf_, 22, 22, GDK_INTERP_BILINEAR);
    if (scaled) {
      unref_scaled = true;
      w = gdk_pixbuf_get_width(scaled);
      h = gdk_pixbuf_get_height(scaled);
    } else {
      scaled = pixbuf_;
    }
  }

  int rowstride = gdk_pixbuf_get_rowstride(scaled);
  int n_channels = gdk_pixbuf_get_n_channels(scaled);
  const guchar* pixels = gdk_pixbuf_get_pixels(scaled);
  std::vector<uint8_t> argb(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);

  for (int y = 0; y < h; y++) {
    const guchar* row = pixels + y * rowstride;
    for (int x = 0; x < w; x++) {
      const guchar* px = row + x * n_channels;
      uint8_t r = n_channels >= 1 ? px[0] : 0;
      uint8_t g = n_channels >= 2 ? px[1] : r;
      uint8_t b = n_channels >= 3 ? px[2] : r;
      uint8_t a = n_channels >= 4 ? px[3] : 255;
      size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4u;
      argb[idx + 0] = a;
      argb[idx + 1] = r;
      argb[idx + 2] = g;
      argb[idx + 3] = b;
    }
  }

  GVariant* bytes =
      g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, argb.data(), argb.size(), sizeof(uint8_t));
  g_variant_builder_add(&builder, "(ii@ay)", static_cast<gint32>(w), static_cast<gint32>(h), bytes);

  if (unref_scaled) g_object_unref(scaled);
  return g_variant_builder_end(&builder);
}

GVariant* SniTray::sni_get_property(GDBusConnection*, const gchar*, const gchar*, const gchar*,
                                    const gchar* property_name, GError** error,
                                    gpointer user_data) {
  auto* self = static_cast<SniTray*>(user_data);
  if (g_strcmp0(property_name, "Category") == 0) {
    return g_variant_new_string("ApplicationStatus");
  }
  if (g_strcmp0(property_name, "Id") == 0) {
    return g_variant_new_string(self->app_id_.c_str());
  }
  if (g_strcmp0(property_name, "Title") == 0) {
    return g_variant_new_string(self->app_id_.c_str());
  }
  if (g_strcmp0(property_name, "Status") == 0) {
    return g_variant_new_string("Active");
  }
  if (g_strcmp0(property_name, "WindowId") == 0) {
    return g_variant_new_int32(0);
  }
  if (g_strcmp0(property_name, "IconThemePath") == 0) {
    return g_variant_new_string("");
  }
  if (g_strcmp0(property_name, "Menu") == 0) {
    return g_variant_new_object_path(self->menu_id_.empty() ? "/NO_DBUSMENU" : "/MenuBar");
  }
  if (g_strcmp0(property_name, "ItemIsMenu") == 0) {
    return g_variant_new_boolean(!self->menu_id_.empty());
  }
  if (g_strcmp0(property_name, "IconName") == 0 ||
      g_strcmp0(property_name, "OverlayIconName") == 0 ||
      g_strcmp0(property_name, "AttentionIconName") == 0) {
    return g_variant_new_string("");
  }
  if (g_strcmp0(property_name, "IconPixmap") == 0) {
    return self->build_icon_pixmap_variant();
  }
  if (g_strcmp0(property_name, "OverlayIconPixmap") == 0 ||
      g_strcmp0(property_name, "AttentionIconPixmap") == 0) {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a(iiay)"));
    return g_variant_builder_end(&b);
  }
  if (g_strcmp0(property_name, "ToolTip") == 0) {
    GVariantBuilder empty_imgs;
    g_variant_builder_init(&empty_imgs, G_VARIANT_TYPE("a(iiay)"));
    return g_variant_new("(s@a(iiay)ss)", "", g_variant_builder_end(&empty_imgs),
                         self->app_id_.c_str(), "");
  }
  g_set_error(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY, "Unknown property %s",
              property_name);
  return nullptr;
}

GVariant* SniTray::build_props_dict(const MenuItemModel& node,
                                    const std::vector<std::string>& filter) const {
  GVariantBuilder props;
  g_variant_builder_init(&props, G_VARIANT_TYPE("a{sv}"));

  if (node.id == 0) {
    if (!node.children.empty() && wants_prop(filter, "children-display")) {
      g_variant_builder_add(&props, "{sv}", "children-display", g_variant_new_string("submenu"));
    }
    return g_variant_builder_end(&props);
  }

  if (node.separator) {
    if (wants_prop(filter, "type")) {
      g_variant_builder_add(&props, "{sv}", "type", g_variant_new_string("separator"));
    }
    if (wants_prop(filter, "visible")) {
      g_variant_builder_add(&props, "{sv}", "visible", g_variant_new_boolean(TRUE));
    }
    return g_variant_builder_end(&props);
  }

  if (wants_prop(filter, "label")) {
    g_variant_builder_add(&props, "{sv}", "label", g_variant_new_string(node.label.c_str()));
  }
  if (wants_prop(filter, "enabled")) {
    g_variant_builder_add(&props, "{sv}", "enabled", g_variant_new_boolean(node.enabled));
  }
  if (wants_prop(filter, "visible")) {
    g_variant_builder_add(&props, "{sv}", "visible", g_variant_new_boolean(TRUE));
  }
  if (!node.children.empty()) {
    if (wants_prop(filter, "children-display")) {
      g_variant_builder_add(&props, "{sv}", "children-display", g_variant_new_string("submenu"));
    }
  } else if (!node.toggle_type.empty()) {
    if (wants_prop(filter, "toggle-type")) {
      g_variant_builder_add(&props, "{sv}", "toggle-type",
                            g_variant_new_string(node.toggle_type.c_str()));
    }
    if (wants_prop(filter, "toggle-state")) {
      g_variant_builder_add(&props, "{sv}", "toggle-state",
                            g_variant_new_int32(node.checked ? 1 : 0));
    }
  }

  return g_variant_builder_end(&props);
}

GVariant* SniTray::build_layout_variant(const MenuItemModel& node, int32_t depth,
                                        const std::vector<std::string>& props) const {
  GVariant* dict = build_props_dict(node, props);
  GVariantBuilder children_builder;
  g_variant_builder_init(&children_builder, G_VARIANT_TYPE("av"));
  if (depth != 0) {
    int32_t next_depth = (depth < 0) ? -1 : (depth - 1);
    for (const auto& child : node.children) {
      GVariant* child_item = build_layout_variant(child, next_depth, props);
      g_variant_builder_add(&children_builder, "v", child_item);
    }
  }
  return g_variant_new("(i@a{sv}@av)", static_cast<gint32>(node.id), dict,
                       g_variant_builder_end(&children_builder));
}

void SniTray::handle_menu_event(int32_t id, const std::string& event_id) {
  if (event_id != "clicked") return;
  auto it = item_onclicks_.find(id);
  if (it == item_onclicks_.end()) return;
  if (on_menu_click_) on_menu_click_(menu_id_, it->second);
}

void SniTray::menu_method_call(GDBusConnection*, const gchar*, const gchar*, const gchar*,
                               const gchar* method_name, GVariant* parameters,
                               GDBusMethodInvocation* invocation, gpointer user_data) {
  auto* self = static_cast<SniTray*>(user_data);

  if (g_strcmp0(method_name, "GetLayout") == 0) {
    gint32 parent_id = 0;
    gint32 depth = -1;
    GVariant* prop_names_var = nullptr;
    g_variant_get(parameters, "(ii@as)", &parent_id, &depth, &prop_names_var);
    auto props = strv_from_variant(prop_names_var);
    if (prop_names_var) g_variant_unref(prop_names_var);

    const MenuItemModel* node = self->find_menu_node(parent_id);
    if (!node) node = &self->root_menu_;
    GVariant* layout = self->build_layout_variant(*node, depth, props);
    g_dbus_method_invocation_return_value(
        invocation, g_variant_new("(u@(ia{sv}av))", self->menu_revision_, layout));
    return;
  }

  if (g_strcmp0(method_name, "GetGroupProperties") == 0) {
    GVariant* ids_var = nullptr;
    GVariant* prop_names_var = nullptr;
    g_variant_get(parameters, "(@ai@as)", &ids_var, &prop_names_var);
    auto props = strv_from_variant(prop_names_var);

    GVariantBuilder out;
    g_variant_builder_init(&out, G_VARIANT_TYPE("a(ia{sv})"));
    if (ids_var) {
      GVariantIter iter;
      gint32 id = 0;
      g_variant_iter_init(&iter, ids_var);
      while (g_variant_iter_next(&iter, "i", &id)) {
        if (const MenuItemModel* node = self->find_menu_node(id)) {
          g_variant_builder_add(&out, "(i@a{sv})", id, self->build_props_dict(*node, props));
        }
      }
      g_variant_unref(ids_var);
    }
    if (prop_names_var) g_variant_unref(prop_names_var);
    g_dbus_method_invocation_return_value(invocation,
                                          g_variant_new("(@a(ia{sv}))", g_variant_builder_end(&out)));
    return;
  }

  if (g_strcmp0(method_name, "GetProperty") == 0) {
    gint32 id = 0;
    const gchar* prop = nullptr;
    g_variant_get(parameters, "(i&s)", &id, &prop);
    const MenuItemModel* node = self->find_menu_node(id);
    GVariant* val = nullptr;
    if (node && prop) {
      if (g_strcmp0(prop, "label") == 0) val = g_variant_new_string(node->label.c_str());
      else if (g_strcmp0(prop, "enabled") == 0) val = g_variant_new_boolean(node->enabled);
      else if (g_strcmp0(prop, "visible") == 0) val = g_variant_new_boolean(TRUE);
      else if (g_strcmp0(prop, "type") == 0 && node->separator)
        val = g_variant_new_string("separator");
      else if (g_strcmp0(prop, "toggle-type") == 0 && !node->toggle_type.empty())
        val = g_variant_new_string(node->toggle_type.c_str());
      else if (g_strcmp0(prop, "toggle-state") == 0 && !node->toggle_type.empty())
        val = g_variant_new_int32(node->checked ? 1 : 0);
    }
    if (!val) val = g_variant_new_string("");
    g_dbus_method_invocation_return_value(invocation, g_variant_new("(v)", val));
    return;
  }

  if (g_strcmp0(method_name, "Event") == 0) {
    gint32 id = 0;
    const gchar* event_id = nullptr;
    GVariant* data = nullptr;
    guint32 ts = 0;
    g_variant_get(parameters, "(i&svu)", &id, &event_id, &data, &ts);
    if (data) g_variant_unref(data);
    if (event_id) self->handle_menu_event(id, event_id);
    g_dbus_method_invocation_return_value(invocation, nullptr);
    return;
  }

  if (g_strcmp0(method_name, "EventGroup") == 0) {
    GVariant* events = nullptr;
    g_variant_get(parameters, "(@a(isvu))", &events);
    if (events) {
      GVariantIter iter;
      gint32 id = 0;
      const gchar* event_id = nullptr;
      GVariant* data = nullptr;
      guint32 ts = 0;
      g_variant_iter_init(&iter, events);
      while (g_variant_iter_next(&iter, "(i&svu)", &id, &event_id, &data, &ts)) {
        if (event_id) self->handle_menu_event(id, event_id);
        if (data) g_variant_unref(data);
      }
      g_variant_unref(events);
    }
    GVariantBuilder errs;
    g_variant_builder_init(&errs, G_VARIANT_TYPE("ai"));
    g_dbus_method_invocation_return_value(invocation,
                                          g_variant_new("(@ai)", g_variant_builder_end(&errs)));
    return;
  }

  if (g_strcmp0(method_name, "AboutToShow") == 0) {
    g_dbus_method_invocation_return_value(invocation, g_variant_new("(b)", FALSE));
    return;
  }

  if (g_strcmp0(method_name, "AboutToShowGroup") == 0) {
    GVariantBuilder needed;
    GVariantBuilder errs;
    g_variant_builder_init(&needed, G_VARIANT_TYPE("ai"));
    g_variant_builder_init(&errs, G_VARIANT_TYPE("ai"));
    g_dbus_method_invocation_return_value(
        invocation,
        g_variant_new("(@ai@ai)", g_variant_builder_end(&needed), g_variant_builder_end(&errs)));
    return;
  }

  g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD,
                                        "Unknown method %s", method_name);
}

GVariant* SniTray::menu_get_property(GDBusConnection*, const gchar*, const gchar*, const gchar*,
                                     const gchar* property_name, GError** error, gpointer) {
  if (g_strcmp0(property_name, "Version") == 0) {
    return g_variant_new_uint32(3);
  }
  if (g_strcmp0(property_name, "Status") == 0) {
    return g_variant_new_string("normal");
  }
  if (g_strcmp0(property_name, "TextDirection") == 0) {
    return g_variant_new_string("ltr");
  }
  if (g_strcmp0(property_name, "IconThemePath") == 0) {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("as"));
    return g_variant_builder_end(&b);
  }
  g_set_error(error, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_PROPERTY, "Unknown property %s",
              property_name);
  return nullptr;
}
