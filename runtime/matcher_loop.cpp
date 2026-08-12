#include "matcher_loop.hpp"

#include <immintrin.h>  // _mm_pause

#include "platform.hpp"

namespace ome::runtime {

MatcherLoop::MatcherLoop(OrderBook& book, std::vector<MatcherRingBinding> bindings)
    : book_(&book), bindings_(std::move(bindings)) {}

bool MatcherLoop::poll_once() noexcept {
    bool worked = false;
    InboundMsg msg;
    for (auto& binding : bindings_) {
        for (int i = 0; i < kIngressBatch && binding.ingress->try_pop(msg); ++i) {
            worked = true;
            AckInfo ack_info;
            book_->on_msg(msg, &ack_info);
            if (ack_info.has_new_id) {
                const ClientAck ack{ack_info.client_ref, ack_info.engine_id};
                if (!binding.acks->try_push(ack)) {
                    dropped_acks_.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    }
    return worked;
}

void MatcherLoop::run(int pin_core) {
    if (pin_core >= 0) pin_current_thread(pin_core);
    while (!stop_.load(std::memory_order_relaxed)) {
        if (!poll_once()) _mm_pause();
    }
    // Same reasoning as JournalWriter::run(): stop() may land in the gap
    // between a producer's last push and our last poll_once(); one more
    // unconditional pass ensures nothing already in the ingress rings is
    // left unprocessed.
    poll_once();
}

}  // namespace ome::runtime
