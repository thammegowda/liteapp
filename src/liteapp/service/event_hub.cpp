#include "liteapp/service/event_hub.h"

#include <algorithm>
#include <chrono>
#include <thread>
#include <utility>

namespace liteapp {

EventHub::EventHub() : cleanup_thread_([this](std::stop_token stop) {
    while (!stop.stop_requested()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (stop.stop_requested()) return;
        const std::lock_guard lock(mutex_);
        std::erase_if(subscribers_, [](const std::shared_ptr<ServiceResponder>& subscriber) {
            return subscriber->cancelled();
        });
    }
}) {}

void EventHub::subscribe(ServiceResponder responder) {
    auto shared = std::make_shared<ServiceResponder>(std::move(responder));
    const std::lock_guard lock(mutex_);
    std::erase_if(subscribers_,
                  [](const std::shared_ptr<ServiceResponder>& subscriber) { return subscriber->cancelled(); });
    for (const auto& [type, payload] : recording_)
        if (!shared->emit(type, payload)) return;
    if (shared->cancelled()) return;
    subscribers_.push_back(std::move(shared));
}

void EventHub::publish(std::string_view type, const nlohmann::json& payload, bool record) {
    const std::lock_guard lock(mutex_);
    if (recording_open_ && record) recording_.emplace_back(std::string(type), payload);
    std::erase_if(subscribers_, [&](const std::shared_ptr<ServiceResponder>& subscriber) {
        return subscriber->cancelled() || !subscriber->emit(type, payload);
    });
}

void EventHub::begin_recording() {
    const std::lock_guard lock(mutex_);
    recording_.clear();
    recording_open_ = true;
}

void EventHub::end_recording() {
    const std::lock_guard lock(mutex_);
    recording_.clear();
    recording_open_ = false;
}

void EventHub::close() {
    const std::lock_guard lock(mutex_);
    for (auto& subscriber : subscribers_) static_cast<void>(subscriber->complete());
    subscribers_.clear();
}

}  // namespace liteapp
