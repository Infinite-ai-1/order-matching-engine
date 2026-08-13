#include "l3_fanout.hpp"

namespace ome::md {

bool L3Fanout::subscribe(ome::EventRing& ring) noexcept {
    if (count_ >= kMaxL3Subscribers) return false;
    subscribers_[count_] = &ring;
    dropped_[count_] = 0;
    ++count_;
    return true;
}

void L3Fanout::publish(const ome::EngineEvent& ev) noexcept {
    for (std::uint32_t i = 0; i < count_; ++i) {
        if (!subscribers_[i]->try_push(ev)) ++dropped_[i];
    }
}

std::uint64_t L3Fanout::dropped(std::uint32_t subscriber_idx) const noexcept {
    return subscriber_idx < count_ ? dropped_[subscriber_idx] : 0;
}

}  // namespace ome::md
