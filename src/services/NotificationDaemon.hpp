#pragma once

#include "services/NotificationServer.hpp"
#include "services/Notifications.hpp"

#include <gio/gio.h>

#include <cstdint>
#include <condition_variable>
#include <mutex>
#include <unordered_map>

namespace realmheart::services {

class NotificationDaemon {
public:
    NotificationDaemon(NotificationServer& server, NotificationHistory& history);
    ~NotificationDaemon();

    NotificationDaemon(const NotificationDaemon&) = delete;
    NotificationDaemon& operator=(const NotificationDaemon&) = delete;

    // start() captures the caller's thread-default context. stop() marshals
    // cleanup to that same context when invoked from another thread.
    bool start();
    void stop();

private:
    static void on_bus_acquired(
        GDBusConnection* connection,
        const gchar* name,
        gpointer user_data
    );
    static void on_name_acquired(
        GDBusConnection* connection,
        const gchar* name,
        gpointer user_data
    );
    static void on_name_lost(
        GDBusConnection* connection,
        const gchar* name,
        gpointer user_data
    );
    static void on_method_call(
        GDBusConnection* connection,
        const gchar* sender,
        const gchar* object_path,
        const gchar* interface_name,
        const gchar* method_name,
        GVariant* parameters,
        GDBusMethodInvocation* invocation,
        gpointer user_data
    );

    void register_object(GDBusConnection* connection);
    void reset_connection(GDBusConnection* connection = nullptr);
    void stop_on_context();
    void handle_method_call(
        GDBusConnection* connection,
        const gchar* method_name,
        GVariant* parameters,
        GDBusMethodInvocation* invocation
    );
    void emit_closed(GDBusConnection* connection, std::uint32_t id, std::uint32_t reason);
    void emit_action_invoked(GDBusConnection* connection, std::uint32_t id, const std::string& action_key);
    void schedule_expiration(std::uint32_t id, int timeout_ms);
    void cancel_expiration(std::uint32_t id);

    NotificationServer& server_;
    NotificationHistory& history_;
    guint owner_id_ = 0;
    guint registration_id_ = 0;
    GDBusConnection* connection_ = nullptr;
    GDBusNodeInfo* node_info_ = nullptr;
    std::unordered_map<std::uint32_t, guint> expiration_sources_;
    GMainContext* context_ = nullptr;
    std::mutex lifecycle_mutex_;
    bool stopping_ = false;
};

} // namespace realmheart::services
