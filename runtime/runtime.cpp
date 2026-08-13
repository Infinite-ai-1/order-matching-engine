#include "runtime.hpp"

#include <utility>

namespace ome::runtime {

Runtime::Runtime(RuntimeConfig config) : config_(std::move(config)) {
    events_ = std::make_unique<EventRing>();
    md_events_ = std::make_unique<EventRing>();

    for (std::uint32_t i = 0; i < config_.num_gateways; ++i) {
        ingress_rings_.push_back(std::make_unique<IngressRing>());
        ack_rings_.push_back(std::make_unique<AckRing>());
    }
    for (std::uint32_t i = 0; i < config_.num_gateways; ++i) {
        const std::string inbound_path = (i < config_.gateway_inbound_journal_paths.size())
                                              ? config_.gateway_inbound_journal_paths[i]
                                              : std::string();
        gateways_.push_back(std::make_unique<Gateway>(i, *ingress_rings_[i], *ack_rings_[i],
                                                        config_.band_base, config_.tick_size, inbound_path));
    }

    book_ = std::make_unique<OrderBook>(config_.pool_capacity, *events_, config_.band_base,
                                         config_.tick_size, md_events_.get());

    std::vector<MatcherRingBinding> bindings;
    bindings.reserve(config_.num_gateways);
    for (std::uint32_t i = 0; i < config_.num_gateways; ++i) {
        bindings.push_back(MatcherRingBinding{ingress_rings_[i].get(), ack_rings_[i].get()});
    }
    matcher_ = std::make_unique<MatcherLoop>(*book_, std::move(bindings));

    journal_ = std::make_unique<JournalWriter>(*events_, config_.journal_path);

    publisher_ = std::make_unique<ome::md::Publisher>(*md_events_, config_.band_base);
}

Runtime::~Runtime() {
    if (started_ && !stopped_) shutdown();
}

void Runtime::set_stp_policy(std::uint32_t account, StpPolicy policy) {
    book_->set_stp_policy(account, policy);
}

void Runtime::start() {
    matcher_thread_ = std::thread([this] { matcher_->run(config_.matcher_core); });
    journal_thread_ = std::thread([this] { journal_->run(config_.journal_core); });
    md_thread_ = std::thread([this] { publisher_->run(config_.md_core); });
    started_ = true;
}

void Runtime::shutdown() {
    if (stopped_) return;
    // Order matters: stop+join the matcher first, so it has produced
    // every event it ever will (to BOTH the report ring and the MD ring --
    // OrderBook::emit()/emit_level_delta() write both from within the same
    // on_msg call) before the journal writer and the MD publisher do their
    // own final drain passes (see JournalWriter::run, md::Publisher::run).
    matcher_->stop();
    if (matcher_thread_.joinable()) matcher_thread_.join();
    journal_->stop();
    if (journal_thread_.joinable()) journal_thread_.join();
    publisher_->stop();
    if (md_thread_.joinable()) md_thread_.join();
    stopped_ = true;
}

}  // namespace ome::runtime
