#pragma once

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gio/gio.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

struct MenuItemModel {
  int32_t id = 0;
  std::string label;
  std::string onclick;
  bool separator = false;
  bool enabled = true;
  bool checked = false;
  std::string toggle_type;  // "", "checkmark", "radio"
  std::vector<MenuItemModel> children;
};

class SniTray {
 public:
  using TrayClickFn = std::function<void(const std::string& tray_id)>;
  using MenuClickFn = std::function<void(const std::string& menu_id, const std::string& onclick)>;

  SniTray(std::string tray_id, std::string app_id, TrayClickFn on_tray_click,
          MenuClickFn on_menu_click);
  ~SniTray();

  SniTray(const SniTray&) = delete;
  SniTray& operator=(const SniTray&) = delete;

  void set_icon(GdkPixbuf* pixbuf);
  void set_menu(std::string menu_id, const std::vector<MenuItemModel>& items);

 private:
  void rebuild_menu_index();
  void register_with_watcher();
  void emit_sni_signal(const char* name);
  void emit_layout_updated();
  void emit_menu_properties_changed();

  const MenuItemModel* find_menu_node(int32_t id) const;
  GVariant* build_layout_variant(const MenuItemModel& node, int32_t depth,
                                 const std::vector<std::string>& props) const;
  GVariant* build_props_dict(const MenuItemModel& node,
                             const std::vector<std::string>& filter) const;
  GVariant* build_icon_pixmap_variant() const;

  static void on_bus_acquired(GDBusConnection* conn, const gchar* name, gpointer user_data);
  static void on_name_acquired(GDBusConnection* conn, const gchar* name, gpointer user_data);
  static void on_name_lost(GDBusConnection* conn, const gchar* name, gpointer user_data);
  static void on_watcher_appeared(GDBusConnection* conn, const gchar* name, const gchar* owner,
                                  gpointer user_data);
  static void on_watcher_vanished(GDBusConnection* conn, const gchar* name, gpointer user_data);

  static void sni_method_call(GDBusConnection* conn, const gchar* sender, const gchar* object_path,
                              const gchar* interface_name, const gchar* method_name,
                              GVariant* parameters, GDBusMethodInvocation* invocation,
                              gpointer user_data);
  static GVariant* sni_get_property(GDBusConnection* conn, const gchar* sender,
                                    const gchar* object_path, const gchar* interface_name,
                                    const gchar* property_name, GError** error, gpointer user_data);

  static void menu_method_call(GDBusConnection* conn, const gchar* sender, const gchar* object_path,
                               const gchar* interface_name, const gchar* method_name,
                               GVariant* parameters, GDBusMethodInvocation* invocation,
                               gpointer user_data);
  static GVariant* menu_get_property(GDBusConnection* conn, const gchar* sender,
                                     const gchar* object_path, const gchar* interface_name,
                                     const gchar* property_name, GError** error,
                                     gpointer user_data);

  void handle_menu_event(int32_t id, const std::string& event_id);

  std::string tray_id_;
  std::string app_id_;
  std::string bus_name_;
  std::string menu_id_;
  TrayClickFn on_tray_click_;
  MenuClickFn on_menu_click_;

  GdkPixbuf* pixbuf_ = nullptr;
  MenuItemModel root_menu_;
  std::map<int32_t, std::string> item_onclicks_;
  uint32_t menu_revision_ = 1;

  GDBusConnection* conn_ = nullptr;
  guint bus_owner_id_ = 0;
  guint watcher_id_ = 0;
  guint sni_reg_id_ = 0;
  guint menu_reg_id_ = 0;
  bool name_acquired_ = false;
  bool watcher_present_ = false;
  std::shared_ptr<bool> alive_;
};
