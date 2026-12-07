#pragma once

#include "services/Notifications.hpp"

#include <cstdint>
#include <functional>
#include <list>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace realmheart::services {

class NotificationServer {
public:
    using NotificationHandler = std::function<void(const NotificationEntry&)>;
    using TransientHandler = std::function<void(const NotificationEntry&, int)>;
    using ClosedHandler = std::function<void(std::uint32_t, std::uint32_t)>;
    using ActionHandler = std::function<void(std::uint32_t, const std::string&)>;

    explicit NotificationServer(NotificationHistory& history);

    std::uint32_t notify(
        std::string app_name,
        std::uint32_t replaces_id,
        std::string summary,
        std::string body,
        int timeout_ms = 5000,
        std::vector<NotificationAction> actions = {},
        std::string app_icon = {},
        std::string desktop_entry = {},
        NotificationUrgency urgency = NotificationUrgency::Normal
    );
    bool close(std::uint32_t id, std::uint32_t reason = 3);
    // Invokes a sender-provided action for an active notification: forwards
    // the key to the action handler (the daemon emits ActionInvoked), marks
    // the history entry read, and closes the active (toast) lifecycle.
    // History retention is unaffected, matching close(). Returns false when
    // the id is not active or the key is not one of its actions.
    bool invoke_action(std::uint32_t id, const std::string& action_key);
    void set_notification_handler(NotificationHandler handler);
    void set_transient_handler(TransientHandler handler);
    void set_closed_handler(ClosedHandler handler);
    void set_closed_observer(ClosedHandler observer);
    void set_action_handler(ActionHandler handler);
    [[nodiscard]] bool contains(std::uint32_t id) const;

private:
    std::uint32_t allocate_id();

    NotificationHistory& history_;
    mutable std::mutex mutex_;
    std::uint32_t next_id_ = 1;
    std::size_t max_active_ = 0;
    std::list<std::uint32_t> active_order_;
    std::unordered_map<std::uint32_t, std::list<std::uint32_t>::iterator> active_ids_;
    NotificationHandler notification_handler_;
    TransientHandler transient_handler_;
    ClosedHandler closed_handler_;
    ClosedHandler closed_observer_;
    ActionHandler action_handler_;
};

} // namespace realmheart::services
