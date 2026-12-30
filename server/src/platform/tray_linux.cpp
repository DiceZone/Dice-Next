// The tray icon on Linux: a StatusNotifierItem with a com.canonical.dbusmenu
// menu, which KDE, Xfce, Cinnamon, MATE and GNOME with its AppIndicator
// extension show.
//
// GLib is loaded at run time and only in the helper process: every desktop has
// it, and a server without one neither has nor needs it. What is used of its
// stable C interface is declared here for the same reason.
#include "tray_icon.h"
#include "tray_posix.h"

#include <cstdint>
#include <dlfcn.h>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

struct GError;
struct GVariant;
struct GMainLoop;
struct GDBusConnection;
struct GDBusNodeInfo;
struct GDBusInterfaceInfo;
struct GDBusMethodInvocation;

struct GDBusInterfaceVTable {
    void (*method_call)(GDBusConnection*, const char* sender, const char* path, const char* interface,
                        const char* method, GVariant* arguments, GDBusMethodInvocation*, void*);
    GVariant* (*get_property)(GDBusConnection*, const char* sender, const char* path, const char* interface,
                              const char* property, GError**, void*);
    int (*set_property)(GDBusConnection*, const char*, const char*, const char*, const char*, GVariant*, GError**, void*);
    void* padding[8];
};

using NameAppeared = void (*)(GDBusConnection*, const char* name, const char* owner, void*);
using NameVanished = void (*)(GDBusConnection*, const char* name, void*);
using SignalReceived = void (*)(GDBusConnection*, const char* sender, const char* path, const char* interface,
                                const char* signal, GVariant* arguments, void*);
using FdReady = int (*)(int fd, int condition, void*);

constexpr int kSessionBus = 2;            // G_BUS_TYPE_SESSION
constexpr int kNoAutoStart = 1;           // G_DBUS_CALL_FLAGS_NO_AUTO_START
constexpr int kReadableOrClosed = 1 | 16; // G_IO_IN | G_IO_HUP

#define GLIB_FUNCTIONS(X)                                                                                          \
    X(g_main_loop_new, GMainLoop*, (void* context, int running))                                                   \
    X(g_main_loop_run, void, (GMainLoop*))                                                                         \
    X(g_main_loop_quit, void, (GMainLoop*))                                                                        \
    X(g_unix_fd_add, unsigned, (int fd, int condition, FdReady, void*))                                            \
    X(g_variant_new_parsed, GVariant*, (const char* format, ...))                                                  \
    X(g_variant_new_fixed_array, GVariant*, (const char* type, const void* items, size_t count, size_t size))      \
    X(g_variant_get_child_value, GVariant*, (GVariant*, size_t index))                                             \
    X(g_variant_n_children, size_t, (GVariant*))                                                                   \
    X(g_variant_get_int32, int32_t, (GVariant*))                                                                   \
    X(g_variant_get_boolean, int, (GVariant*))                                                                     \
    X(g_variant_get_variant, GVariant*, (GVariant*))                                                               \
    X(g_variant_get_string, const char*, (GVariant*, size_t* length))                                              \
    X(g_variant_unref, void, (GVariant*))                                                                          \
    X(g_bus_get_sync, GDBusConnection*, (int type, void* cancellable, GError**))                                   \
    X(g_bus_watch_name_on_connection, unsigned, (GDBusConnection*, const char* name, int flags, NameAppeared,      \
                                                 NameVanished, void*, void (*destroy)(void*)))                     \
    X(g_dbus_node_info_new_for_xml, GDBusNodeInfo*, (const char* xml, GError**))                                   \
    X(g_dbus_node_info_lookup_interface, GDBusInterfaceInfo*, (GDBusNodeInfo*, const char* name))                  \
    X(g_dbus_connection_register_object, unsigned, (GDBusConnection*, const char* path, GDBusInterfaceInfo*,       \
                                                    const GDBusInterfaceVTable*, void*, void (*destroy)(void*),    \
                                                    GError**))                                                     \
    X(g_dbus_connection_signal_subscribe, unsigned, (GDBusConnection*, const char* sender, const char* interface,  \
                                                     const char* member, const char* path, const char* arg0,       \
                                                     int flags, SignalReceived, void*, void (*destroy)(void*)))    \
    X(g_dbus_connection_call_sync, GVariant*, (GDBusConnection*, const char* name, const char* path,               \
                                               const char* interface, const char* method, GVariant* arguments,     \
                                               const char* reply, int flags, int timeout, void* cancellable,       \
                                               GError**))                                                          \
    X(g_dbus_connection_emit_signal, int, (GDBusConnection*, const char* destination, const char* path,            \
                                           const char* interface, const char* signal, GVariant*, GError**))        \
    X(g_dbus_method_invocation_return_value, void, (GDBusMethodInvocation*, GVariant*))                            \
    X(g_filename_to_uri, char*, (const char* filename, const char* host, GError**))                                \
    X(g_app_info_launch_default_for_uri, int, (const char* uri, void* context, GError**))

#define DECLARE(name, result, arguments) result (*name) arguments = nullptr;
GLIB_FUNCTIONS(DECLARE)
#undef DECLARE

bool loadGlib() {
    void* library = ::dlopen("libgio-2.0.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!library) return false;
    // Also finds what is in GLib itself, which the library depends on.
#define LOAD(name, result, arguments)                                              \
    name = reinterpret_cast<result(*) arguments>(::dlsym(library, #name));         \
    if (!name) return false;
    GLIB_FUNCTIONS(LOAD)
#undef LOAD
    return true;
}

constexpr char kItemPath[] = "/StatusNotifierItem";
constexpr char kItemInterface[] = "org.kde.StatusNotifierItem";
constexpr char kMenuPath[] = "/MenuBar";
constexpr char kWatcher[] = "org.kde.StatusNotifierWatcher";
constexpr char kWatcherPath[] = "/StatusNotifierWatcher";

constexpr char kInterfaces[] = R"(<node>
<interface name='org.kde.StatusNotifierItem'>
  <property name='Category' type='s' access='read'/>
  <property name='Id' type='s' access='read'/>
  <property name='Title' type='s' access='read'/>
  <property name='Status' type='s' access='read'/>
  <property name='WindowId' type='i' access='read'/>
  <property name='IconName' type='s' access='read'/>
  <property name='IconPixmap' type='a(iiay)' access='read'/>
  <property name='ToolTip' type='(sa(iiay)ss)' access='read'/>
  <property name='ItemIsMenu' type='b' access='read'/>
  <property name='Menu' type='o' access='read'/>
  <method name='Activate'><arg type='i' direction='in'/><arg type='i' direction='in'/></method>
  <method name='SecondaryActivate'><arg type='i' direction='in'/><arg type='i' direction='in'/></method>
  <method name='ContextMenu'><arg type='i' direction='in'/><arg type='i' direction='in'/></method>
  <method name='Scroll'><arg type='i' direction='in'/><arg type='s' direction='in'/></method>
  <signal name='NewTitle'/>
  <signal name='NewToolTip'/>
</interface>
<interface name='com.canonical.dbusmenu'>
  <property name='Version' type='u' access='read'/>
  <property name='TextDirection' type='s' access='read'/>
  <property name='Status' type='s' access='read'/>
  <property name='IconThemePath' type='as' access='read'/>
  <method name='GetLayout'>
    <arg type='i' direction='in'/><arg type='i' direction='in'/><arg type='as' direction='in'/>
    <arg type='u' direction='out'/><arg type='(ia{sv}av)' direction='out'/>
  </method>
  <method name='GetGroupProperties'>
    <arg type='ai' direction='in'/><arg type='as' direction='in'/><arg type='a(ia{sv})' direction='out'/>
  </method>
  <method name='GetProperty'>
    <arg type='i' direction='in'/><arg type='s' direction='in'/><arg type='v' direction='out'/>
  </method>
  <method name='Event'>
    <arg type='i' direction='in'/><arg type='s' direction='in'/><arg type='v' direction='in'/><arg type='u' direction='in'/>
  </method>
  <method name='EventGroup'><arg type='a(isvu)' direction='in'/><arg type='ai' direction='out'/></method>
  <method name='AboutToShow'><arg type='i' direction='in'/><arg type='b' direction='out'/></method>
  <method name='AboutToShowGroup'>
    <arg type='ai' direction='in'/><arg type='ai' direction='out'/><arg type='ai' direction='out'/>
  </method>
  <signal name='LayoutUpdated'><arg type='u'/><arg type='i'/></signal>
</interface>
</node>)";

enum MenuId { kFolder = 1, kWeb, kSeparator, kQuitId };

GMainLoop* g_loop = nullptr;
GDBusConnection* g_bus = nullptr;
std::string g_service;
std::string g_tooltip;
std::string g_folder;
std::string g_address;

std::string text(GVariant* parent, size_t index) {
    GVariant* value = g_variant_get_child_value(parent, index);
    const std::string result = g_variant_get_string(value, nullptr);
    g_variant_unref(value);
    return result;
}

int32_t number(GVariant* parent, size_t index) {
    GVariant* value = g_variant_get_child_value(parent, index);
    const int32_t result = g_variant_get_int32(value);
    g_variant_unref(value);
    return result;
}

/// @p event is (isvu): the entry, what happened to it, its data and the time.
void menuEvent(GVariant* event) {
    if (text(event, 1) != "clicked") return;
    switch (number(event, 0)) {
        case kFolder:
            if (const char* uri = g_filename_to_uri(g_folder.c_str(), nullptr, nullptr))
                g_app_info_launch_default_for_uri(uri, nullptr, nullptr);
            break;
        case kWeb: g_app_info_launch_default_for_uri(g_address.c_str(), nullptr, nullptr); break;
        case kQuitId: dice::tray_detail::tellCore("quit"); break;
        default: break;
    }
}

GVariant* menuReply(const std::string& method, GVariant* arguments) {
    using namespace dice::tray_detail;
    if (method == "GetLayout") {
        if (const int32_t parent = number(arguments, 0); parent != 0)
            return g_variant_new_parsed("(uint32 1, (%i, @a{sv} {}, @av []))", parent);
        return g_variant_new_parsed(
            "(uint32 1, (0, {'children-display': <'submenu'>}, ["
            "<(1, {'label': <%s>}, @av [])>, <(2, {'label': <%s>}, @av [])>, "
            "<(3, {'type': <'separator'>}, @av [])>, <(4, {'label': <%s>}, @av [])>]))",
            kOpenFolder, kOpenWeb, kQuit);
    }
    if (method == "GetGroupProperties")
        return g_variant_new_parsed("([(1, {'label': <%s>}), (2, {'label': <%s>}), (3, {'type': <'separator'>}), "
                                    "(4, {'label': <%s>})],)", kOpenFolder, kOpenWeb, kQuit);
    if (method == "GetProperty") return g_variant_new_parsed("(<''>,)");
    if (method == "Event") {
        menuEvent(arguments);
        return nullptr;
    }
    if (method == "EventGroup") {
        GVariant* events = g_variant_get_child_value(arguments, 0);
        for (size_t i = 0; i < g_variant_n_children(events); ++i) {
            GVariant* event = g_variant_get_child_value(events, i);
            menuEvent(event);
            g_variant_unref(event);
        }
        g_variant_unref(events);
        return g_variant_new_parsed("(@ai [],)");
    }
    if (method == "AboutToShow") return g_variant_new_parsed("(false,)");
    if (method == "AboutToShowGroup") return g_variant_new_parsed("(@ai [], @ai [])");
    return nullptr;   // the icon's own methods: the desktop opens the menu
}

/// a(iiay): width, height and the pixels as ARGB in network byte order.
GVariant* iconPixmap() {
    namespace icon = dice::tray_icon;
    std::vector<unsigned char> pixels(sizeof(icon::rgba));
    for (size_t i = 0; i < pixels.size(); i += 4) {
        pixels[i] = icon::rgba[i + 3];
        pixels[i + 1] = icon::rgba[i];
        pixels[i + 2] = icon::rgba[i + 1];
        pixels[i + 3] = icon::rgba[i + 2];
    }
    return g_variant_new_parsed("[(%i, %i, %@ay)]", icon::size, icon::size,
                                g_variant_new_fixed_array("y", pixels.data(), pixels.size(), 1));
}

GVariant* property(const std::string& name) {
    if (name == "Category") return g_variant_new_parsed("'ApplicationStatus'");
    if (name == "Id") return g_variant_new_parsed("'dice-next'");
    if (name == "Title") return g_variant_new_parsed("%s", g_tooltip.c_str());
    if (name == "Status") return g_variant_new_parsed("'Active'");
    if (name == "WindowId") return g_variant_new_parsed("0");
    if (name == "IconName") return g_variant_new_parsed("''");
    if (name == "IconPixmap") return iconPixmap();
    if (name == "ToolTip") return g_variant_new_parsed("('', @a(iiay) [], %s, '')", g_tooltip.c_str());
    if (name == "ItemIsMenu") return g_variant_new_parsed("true");
    if (name == "Menu") return g_variant_new_parsed("objectpath '/MenuBar'");
    return nullptr;
}

GVariant* menuProperty(const std::string& name) {
    if (name == "Version") return g_variant_new_parsed("uint32 3");
    if (name == "TextDirection") return g_variant_new_parsed("'ltr'");
    if (name == "Status") return g_variant_new_parsed("'normal'");
    if (name == "IconThemePath") return g_variant_new_parsed("@as []");
    return nullptr;
}

const GDBusInterfaceVTable kHandlers{
    [](GDBusConnection*, const char*, const char*, const char*, const char* method, GVariant* arguments,
       GDBusMethodInvocation* invocation, void*) {
        g_dbus_method_invocation_return_value(invocation, menuReply(method, arguments));
    },
    [](GDBusConnection*, const char*, const char*, const char* interface, const char* name, GError**, void*) {
        return std::string(interface) == kItemInterface ? property(name) : menuProperty(name);
    },
    nullptr,
    {}};

GVariant* call(const char* name, const char* path, const char* interface, const char* method, GVariant* arguments) {
    return g_dbus_connection_call_sync(g_bus, name, path, interface, method, arguments, nullptr, kNoAutoStart, 2000,
                                       nullptr, nullptr);
}

/// Without a host the desktop has no tray at the moment.
void reportHost() {
    bool shown = false;
    if (GVariant* reply = call(kWatcher, kWatcherPath, "org.freedesktop.DBus.Properties", "Get",
                               g_variant_new_parsed("(%s, 'IsStatusNotifierHostRegistered')", kWatcher))) {
        GVariant* boxed = g_variant_get_child_value(reply, 0);
        GVariant* value = g_variant_get_variant(boxed);
        shown = g_variant_get_boolean(value) != 0;
        g_variant_unref(value);
        g_variant_unref(boxed);
        g_variant_unref(reply);
    }
    dice::tray_detail::tellCore(shown ? "shown" : "hidden");
}

}  // namespace

namespace dice::tray_detail {

int runTrayIcon(uint16_t port, const std::string& folder) {
    if (!loadGlib()) return 1;
    g_folder = folder;
    g_address = "http://localhost:" + std::to_string(port) + "/";
    g_bus = g_bus_get_sync(kSessionBus, nullptr, nullptr);
    GDBusNodeInfo* interfaces = g_dbus_node_info_new_for_xml(kInterfaces, nullptr);
    if (!g_bus || !interfaces) return 1;
    if (!g_dbus_connection_register_object(g_bus, kItemPath, g_dbus_node_info_lookup_interface(interfaces, kItemInterface),
                                           &kHandlers, nullptr, nullptr, nullptr) ||
        !g_dbus_connection_register_object(g_bus, kMenuPath,
                                           g_dbus_node_info_lookup_interface(interfaces, "com.canonical.dbusmenu"),
                                           &kHandlers, nullptr, nullptr, nullptr))
        return 1;
    g_service = "org.kde.StatusNotifierItem-" + std::to_string(::getpid()) + "-1";
    if (GVariant* reply = call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
                               g_variant_new_parsed("(%s, uint32 4)", g_service.c_str())))
        g_variant_unref(reply);

    g_loop = g_main_loop_new(nullptr, 0);
    // The watcher comes and goes with the panel of the desktop.
    g_bus_watch_name_on_connection(
        g_bus, kWatcher, 0,
        [](GDBusConnection*, const char*, const char*, void*) {
            if (GVariant* reply = call(kWatcher, kWatcherPath, kWatcher, "RegisterStatusNotifierItem",
                                       g_variant_new_parsed("(%s,)", g_service.c_str())))
                g_variant_unref(reply);
            reportHost();
        },
        [](GDBusConnection*, const char*, void*) { tellCore("hidden"); }, nullptr, nullptr);
    for (const char* signal : {"StatusNotifierHostRegistered", "StatusNotifierHostUnregistered"})
        g_dbus_connection_signal_subscribe(
            g_bus, kWatcher, kWatcher, signal, kWatcherPath, nullptr, 0,
            [](GDBusConnection*, const char*, const char*, const char*, const char*, GVariant*, void*) { reportHost(); },
            nullptr, nullptr);
    g_unix_fd_add(STDIN_FILENO, kReadableOrClosed, [](int, int, void*) {
        bool changed = false;
        if (!readTooltip(g_tooltip, changed)) {
            g_main_loop_quit(g_loop);
            return 0;
        }
        if (changed)
            for (const char* signal : {"NewTitle", "NewToolTip"})
                g_dbus_connection_emit_signal(g_bus, nullptr, kItemPath, kItemInterface, signal, nullptr, nullptr);
        return 1;
    }, nullptr);
    g_main_loop_run(g_loop);
    return 0;
}

}  // namespace dice::tray_detail
