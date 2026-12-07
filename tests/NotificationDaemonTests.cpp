#include "services/NotificationDaemon.hpp"
#include "services/NotificationServer.hpp"
#include "services/Notifications.hpp"

#include <gio/gio.h>

#include <chrono>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace {

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

struct ClosedSignalState {
    std::mutex mutex;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> events;
};

void on_closed_signal(
    GDBusConnection*,
    const gchar*,
    const gchar*,
    const gchar*,
    const gchar*,
    GVariant* parameters,
    gpointer user_data
) {
    guint32 id = 0;
    guint32 reason = 0;
    g_variant_get(parameters, "(uu)", &id, &reason);
    auto* state = static_cast<ClosedSignalState*>(user_data);
    std::lock_guard lock(state->mutex);
    state->events.emplace_back(id, reason);
}

bool has_closed_signal(ClosedSignalState& state, std::uint32_t id, std::uint32_t reason) {
    std::lock_guard lock(state.mutex);
    for (const auto& event : state.events) {
        if (event == std::pair{id, reason}) return true;
    }
    return false;
}

struct ActionSignalState {
    std::mutex mutex;
    std::vector<std::pair<std::uint32_t, std::string>> events;
};

void on_action_signal(
    GDBusConnection*,
    const gchar*,
    const gchar*,
    const gchar*,
    const gchar*,
    GVariant* parameters,
    gpointer user_data
) {
    guint32 id = 0;
    const gchar* key = nullptr;
    g_variant_get(parameters, "(u&s)", &id, &key);
    auto* state = static_cast<ActionSignalState*>(user_data);
    std::lock_guard lock(state->mutex);
    state->events.emplace_back(id, key != nullptr ? key : "");
}

bool has_action_signal(ActionSignalState& state, std::uint32_t id, const std::string& key) {
    std::lock_guard lock(state.mutex);
    for (const auto& event : state.events) {
        if (event.first == id && event.second == key) return true;
    }
    return false;
}

} // namespace

int main() {
    GMainLoop* loop = nullptr;
    std::thread loop_thread;
    try {
        realmheart::services::NotificationHistory history;
        realmheart::services::NotificationServer server(history);
        realmheart::services::NotificationDaemon daemon(server, history);
        require(daemon.start(), "daemon should begin bus ownership");

        loop = g_main_loop_new(nullptr, FALSE);
        loop_thread = std::thread([loop] { g_main_loop_run(loop); });

        bool acquired = false;
        for (int attempt = 0; attempt < 100; ++attempt) {
            if (history.snapshot().capture_active) {
                acquired = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        require(acquired, "daemon should acquire org.freedesktop.Notifications");

        GError* error = nullptr;
        GDBusConnection* connection = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error);
        require(connection != nullptr, error != nullptr ? error->message : "session bus unavailable");
        g_clear_error(&error);

        GVariantBuilder actions;
        g_variant_builder_init(&actions, G_VARIANT_TYPE("as"));
        GVariantBuilder hints;
        g_variant_builder_init(&hints, G_VARIANT_TYPE("a{sv}"));
        GVariant* reply = g_dbus_connection_call_sync(
            connection,
            "org.freedesktop.Notifications",
            "/org/freedesktop/Notifications",
            "org.freedesktop.Notifications",
            "Notify",
            g_variant_new(
                "(susssasa{sv}i)",
                "realmheart-test",
                0u,
                "",
                "DBus summary",
                "DBus body",
                &actions,
                &hints,
                120
            ),
            G_VARIANT_TYPE("(u)"),
            G_DBUS_CALL_FLAGS_NONE,
            2000,
            nullptr,
            &error
        );
        require(reply != nullptr, error != nullptr ? error->message : "Notify failed");
        g_clear_error(&error);

        guint32 id = 0;
        g_variant_get(reply, "(u)", &id);
        g_variant_unref(reply);
        require(id != 0, "Notify should return a non-zero id");
        require(server.contains(id), "new notification must be active before expiry");

        ClosedSignalState closed_signal;
        const guint subscription = g_dbus_connection_signal_subscribe(
            connection,
            "org.freedesktop.Notifications",
            "org.freedesktop.Notifications",
            "NotificationClosed",
            "/org/freedesktop/Notifications",
            nullptr,
            G_DBUS_SIGNAL_FLAGS_NONE,
            on_closed_signal,
            &closed_signal,
            nullptr
        );
        require(subscription != 0, "NotificationClosed signal subscription must succeed");

        auto snapshot = history.snapshot();
        require(snapshot.entries.size() == 1, "Notify should enter history");
        require(snapshot.entries.front().summary == "DBus summary", "Notify summary should survive DBus");

        bool expired = false;
        for (int attempt = 0; attempt < 100; ++attempt) {
            if (!server.contains(id) && has_closed_signal(closed_signal, id, 1)) {
                expired = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        require(expired, "expired notification must leave active state and emit reason 1");
        require(!server.contains(id), "expired notification must be inactive");
        require(has_closed_signal(closed_signal, id, 1), "expiry must emit NotificationClosed reason 1");
        snapshot = history.snapshot();
        require(snapshot.entries.size() == 1, "toast expiration must preserve sidebar history");

        // Capabilities must advertise actions now that the daemon honors them.
        GVariant* caps_reply = g_dbus_connection_call_sync(
            connection,
            "org.freedesktop.Notifications",
            "/org/freedesktop/Notifications",
            "org.freedesktop.Notifications",
            "GetCapabilities",
            g_variant_new("()"),
            G_VARIANT_TYPE("(@as)"),
            G_DBUS_CALL_FLAGS_NONE,
            2000,
            nullptr,
            &error
        );
        require(caps_reply != nullptr, error != nullptr ? error->message : "GetCapabilities failed");
        g_clear_error(&error);
        {
            GVariant* caps = nullptr;
            g_variant_get(caps_reply, "(@as)", &caps);
            bool has_actions = false;
            GVariantIter caps_iter;
            g_variant_iter_init(&caps_iter, caps);
            const gchar* capability = nullptr;
            while (g_variant_iter_loop(&caps_iter, "&s", &capability)) {
                if (capability != nullptr && std::string(capability) == "actions") {
                    has_actions = true;
                }
            }
            require(has_actions, "GetCapabilities must advertise actions");
            g_variant_unref(caps);
        }
        g_variant_unref(caps_reply);

        // Actionable notification: actions, app_icon, urgency and
        // desktop-entry hints must survive the D-Bus boundary, and
        // invoke_action must emit ActionInvoked back to senders.
        ActionSignalState action_signal;
        const guint action_subscription = g_dbus_connection_signal_subscribe(
            connection,
            "org.freedesktop.Notifications",
            "org.freedesktop.Notifications",
            "ActionInvoked",
            "/org/freedesktop/Notifications",
            nullptr,
            G_DBUS_SIGNAL_FLAGS_NONE,
            on_action_signal,
            &action_signal,
            nullptr
        );
        require(action_subscription != 0, "ActionInvoked subscription must succeed");

        GVariantBuilder action_list;
        g_variant_builder_init(&action_list, G_VARIANT_TYPE("as"));
        g_variant_builder_add(&action_list, "s", "default");
        g_variant_builder_add(&action_list, "s", "Open");
        g_variant_builder_add(&action_list, "s", "snooze");
        g_variant_builder_add(&action_list, "s", "Snooze");
        GVariantBuilder action_hints;
        g_variant_builder_init(&action_hints, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&action_hints, "{sv}", "urgency", g_variant_new_byte(2));
        g_variant_builder_add(&action_hints, "{sv}", "desktop-entry", g_variant_new_string("firefox"));
        GVariant* action_reply = g_dbus_connection_call_sync(
            connection,
            "org.freedesktop.Notifications",
            "/org/freedesktop/Notifications",
            "org.freedesktop.Notifications",
            "Notify",
            g_variant_new(
                "(susssasa{sv}i)",
                "realmheart-test",
                0u,
                "firefox",
                "Actionable summary",
                "Actionable body",
                &action_list,
                &action_hints,
                0
            ),
            G_VARIANT_TYPE("(u)"),
            G_DBUS_CALL_FLAGS_NONE,
            2000,
            nullptr,
            &error
        );
        require(action_reply != nullptr, error != nullptr ? error->message : "actionable Notify failed");
        g_clear_error(&error);
        guint32 action_id = 0;
        g_variant_get(action_reply, "(u)", &action_id);
        g_variant_unref(action_reply);
        require(action_id != 0, "actionable Notify should return a non-zero id");

        snapshot = history.snapshot();
        require(snapshot.entries.size() == 2, "actionable Notify should enter history");
        const auto& actionable_entry = snapshot.entries.back();
        require(actionable_entry.actions.size() == 2, "D-Bus actions must be retained in pairs");
        require(actionable_entry.actions[0].key == "default" &&
                    actionable_entry.actions[0].label == "Open",
                "first action pair must survive D-Bus");
        require(actionable_entry.app_icon == "firefox", "app_icon must survive D-Bus");
        require(actionable_entry.desktop_entry == "firefox", "desktop-entry hint must be retained");
        require(actionable_entry.urgency == realmheart::services::NotificationUrgency::Critical,
                "urgency hint must map to critical");

        require(server.invoke_action(action_id, "default"),
                "invoking the default action should succeed");
        bool invoked = false;
        for (int attempt = 0; attempt < 200; ++attempt) {
            if (has_action_signal(action_signal, action_id, "default")) {
                invoked = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        require(invoked, "invoke_action must emit ActionInvoked with the action key");
        require(!server.contains(action_id), "invoked notification must leave active state");
        snapshot = history.snapshot();
        require(snapshot.entries.size() == 2, "invocation must preserve sidebar history");
        require(!snapshot.entries.back().unread, "invoked entry must become read");
        g_dbus_connection_signal_unsubscribe(connection, action_subscription);

        reply = g_dbus_connection_call_sync(
            connection,
            "org.freedesktop.Notifications",
            "/org/freedesktop/Notifications",
            "org.freedesktop.Notifications",
            "CloseNotification",
            g_variant_new("(u)", id),
            nullptr,
            G_DBUS_CALL_FLAGS_NONE,
            2000,
            nullptr,
            &error
        );
        require(reply == nullptr, "CloseNotification must reject an expired id");
        require(error != nullptr, "invalid CloseNotification must return a D-Bus error");
        g_clear_error(&error);
        require(history.snapshot().entries.size() == 2, "CloseNotification must preserve sidebar history");
        g_dbus_connection_signal_unsubscribe(connection, subscription);

        g_object_unref(connection);
        daemon.stop();
        g_main_loop_quit(loop);
        loop_thread.join();
        g_main_loop_unref(loop);
    } catch (const std::exception& error) {
        if (loop != nullptr) g_main_loop_quit(loop);
        if (loop_thread.joinable()) loop_thread.join();
        if (loop != nullptr) g_main_loop_unref(loop);
        std::cerr << "NotificationDaemonTests failed: " << error.what() << '\n';
        return 1;
    }

    std::cout << "NotificationDaemonTests passed\n";
    return 0;
}
