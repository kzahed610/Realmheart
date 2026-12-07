#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace realmheart::services {

struct NotificationLimits {
    static constexpr std::size_t max_app_name_bytes = 256;
    static constexpr std::size_t max_summary_bytes = 4 * 1024;
    static constexpr std::size_t max_body_bytes = 64 * 1024;
    static constexpr std::size_t max_actions = 8;
    static constexpr std::size_t max_action_key_bytes = 128;
    static constexpr std::size_t max_action_label_bytes = 256;
};

enum class NotificationUrgency : std::uint8_t {
    Low = 0,
    Normal = 1,
    Critical = 2,
};

struct NotificationAction {
    std::string key;
    std::string label;
    bool operator==(const NotificationAction&) const = default;
};

struct NotificationEntry {
    std::uint32_t id = 0;
    std::string app_name;
    std::string summary;
    std::string body;
    bool unread = true;
    std::vector<NotificationAction> actions;
    std::string app_icon;
    std::string desktop_entry;
    NotificationUrgency urgency = NotificationUrgency::Normal;
};

struct NotificationSnapshot {
    std::vector<NotificationEntry> entries;
    std::size_t unread_count = 0;
    bool capture_active = false;
};

void bound_notification_payload(NotificationEntry& entry);

class NotificationHistory {
private:
    struct SubscriberRegistry;

public:
    // Subscribers only need an invalidation signal. Passing a complete history
    // snapshot here caused one multi-megabyte copy to be retained by every
    // queued GTK idle callback during notification bursts.
    using ChangedCallback = std::function<void()>;

    class Subscription {
    public:
        Subscription() = default;
        ~Subscription();
        Subscription(const Subscription&) = delete;
        Subscription& operator=(const Subscription&) = delete;
        Subscription(Subscription&& other) noexcept;
        Subscription& operator=(Subscription&& other) noexcept;
        void reset();

    private:
        friend class NotificationHistory;
        Subscription(std::weak_ptr<SubscriberRegistry> registry, std::size_t id)
            : registry_(std::move(registry)), id_(id) {}
        std::weak_ptr<SubscriberRegistry> registry_;
        std::size_t id_ = 0;
    };

    explicit NotificationHistory(std::size_t max_entries = 100);

    void upsert(NotificationEntry entry);
    bool dismiss(std::uint32_t id);
    bool mark_read(std::uint32_t id);
    void mark_all_read();
    void clear();
    void set_capture_active(bool active);
    [[nodiscard]] NotificationSnapshot snapshot() const;
    [[nodiscard]] std::size_t capacity() const noexcept { return max_entries_; }
    [[nodiscard]] Subscription subscribe(ChangedCallback callback);

private:
    struct SubscriberRegistry {
        std::mutex mutex;
        std::size_t next_id = 1;
        std::unordered_map<std::size_t, ChangedCallback> callbacks;
    };

    void publish();

    std::size_t max_entries_;
    mutable std::mutex mutex_;
    std::vector<NotificationEntry> entries_;
    bool capture_active_ = false;
    std::shared_ptr<SubscriberRegistry> subscribers_ = std::make_shared<SubscriberRegistry>();
};

} // namespace realmheart::services
