// tests/modules/watch_impl.cpp: C5 consumer conformance fixture (`watch_module`, stepSDK-plan §6.2, §7.1 C5).
//
// Consumes `meter_module` through `::logos::sdk::RouteSet` and the generated
// `::logos::client::MeterModuleClient`, proving all 5 `standin` end-report orders and G339's
// 1024-event delivery bound under `lcn-conform consumer --delivery-bound`, the route lease
// (logos-sdk-common docs/ROUTE-LEASE.md) under `lcn-conform consumer --lease`, a lease over `connect_remote`
// under `--lease-remote`, plus `lcn-conform check`.
// Written to compile cleanly with both exceptions ON and `-fno-exceptions`.
#include "watch_module.hpp"
#include "meter_module_client.hpp"

#include <logos/sdk/consumer.hpp>
#include <logos/sdk/gen/logos_runtime_control.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace logos::sdk;
using logos::client::MeterModuleClient;
using logos::module::WatchModuleBase;

constexpr std::uint32_t kPending = 255u;
constexpr std::uint32_t kNoCall = 0xffffffffu;  // no channel: op 54 asks for nothing

std::uint32_t code_of(const Failure& f) noexcept { return static_cast<std::uint32_t>(static_cast<int>(f.code)); }

::watch::Probe_response make_answer(std::uint32_t code, std::uint64_t value, std::string_view note) {
    ::watch::Probe_response resp;
    resp.code = code;
    resp.value = value;
    std::size_t n = note.size();
    if (n > 512u) {
        n = 512u;
        // Trim back to UTF-8 codepoint boundary so note is always valid UTF-8.
        while (n > 0 && (static_cast<unsigned char>(note[n]) & 0xc0u) == 0x80u) --n;
    }
    resp.note.assign(note.data(), n);
    return resp;
}

int hex_nibble(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

std::string_view trim_ws(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
        s.remove_suffix(1);
    }
    return s;
}

Result<std::vector<std::uint8_t>> parse_hex(std::string_view raw) {
    const std::string_view hex = trim_ws(raw);
    if (hex.size() % 2 != 0) return unexpected(Failure(ErrorCode::InvalidParams, "odd hex length"));
    std::vector<std::uint8_t> out;
    out.reserve(hex.size() / 2);
    for (std::size_t i = 0; i < hex.size(); i += 2) {
        const int hi = hex_nibble(hex[i]);
        const int lo = hex_nibble(hex[i + 1]);
        if (hi < 0 || lo < 0) return unexpected(Failure(ErrorCode::InvalidParams, "invalid hex digit"));
        out.push_back(static_cast<std::uint8_t>((hi << 4) | lo));
    }
    return out;
}

struct CallSlot {
    std::mutex call_mu;
    std::optional<PreparedCall> call;
    std::atomic<std::uint32_t> code{kPending};
    std::atomic<std::uint64_t> value{0};
    std::mutex label_mu;
    std::string label;
};

struct Counters {
    std::atomic<bool> held{false};
    std::atomic<std::size_t> holding{0};
    std::atomic<std::size_t> heard{0};
    std::atomic<std::uint64_t> last{0};
    std::array<std::atomic<std::size_t>, 16> done{};
    std::array<std::atomic<std::size_t>, 16> ends{};
    std::array<std::atomic<std::size_t>, 16> sub_ends{};

    Counters() noexcept {
        for (auto& a : done) a.store(0, std::memory_order_relaxed);
        for (auto& a : ends) a.store(0, std::memory_order_relaxed);
        for (auto& a : sub_ends) a.store(0, std::memory_order_relaxed);
    }

    static void bump(std::array<std::atomic<std::size_t>, 16>& arr, std::uint32_t code) noexcept {
        const std::size_t idx = code < 16u ? static_cast<std::size_t>(code) : 15u;
        arr[idx].fetch_add(1, std::memory_order_seq_cst);
    }

    static std::string summary(const std::array<std::atomic<std::size_t>, 16>& arr) {
        std::string s;
        for (std::size_t i = 0; i < arr.size(); ++i) {
            const std::size_t n = arr[i].load(std::memory_order_seq_cst);
            if (n > 0) {
                s += ' ';
                s += std::to_string(i);
                s += ':';
                s += std::to_string(n);
            }
        }
        return s;
    }

    std::string note() const {
        std::string s;
        s += "done";
        s += summary(done);
        s += " | heard ";
        s += std::to_string(heard.load(std::memory_order_seq_cst));
        s += " | holding ";
        s += std::to_string(holding.load(std::memory_order_seq_cst));
        s += " | ends";
        s += summary(ends);
        s += " | subends";
        s += summary(sub_ends);
        return s;
    }
};

struct RouteEntry {
    std::optional<Route> route;
    std::string route_id;
};

// Subscribes to the meter's changes on `route`, counting them into `counters` (op 6's handler).
// `then` runs at the end of each event's handler.
Result<Subscription> subscribe_changes(const MeterModuleClient& client, const std::shared_ptr<Counters>& counters,
                                       std::function<void()> then = {}) {
    auto c_ev = counters;
    auto c_end = counters;
    return client.subscribe_changed_event(
        [c_ev, then = std::move(then)](const ::meter::Changed_event& ev) {
            c_ev->heard.fetch_add(1, std::memory_order_seq_cst);
            c_ev->last.store(ev.value, std::memory_order_seq_cst);
            c_ev->holding.fetch_add(1, std::memory_order_seq_cst);
            while (c_ev->held.load(std::memory_order_seq_cst)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            c_ev->holding.fetch_sub(1, std::memory_order_seq_cst);
            if (then) then();
        },
        [c_end](ErrorCode reason) {
            Counters::bump(c_end->sub_ends, static_cast<std::uint32_t>(static_cast<int>(reason)));
        });
}

Result<Subscription> subscribe_changes(const Route& route, const std::shared_ptr<Counters>& counters) {
    return subscribe_changes(MeterModuleClient(route), counters);
}

// The lease operations' state (ops 40-52): the clocks the case gives, what the hook and the lease's end saw, and op
// 43's subscription, which the lease carries (route 1) or the hook carries (`carry`, route 2) to each new handle.
struct LeaseProbe {
    std::atomic<std::uint64_t> now{0};
    std::atomic<std::uint64_t> monotonic{0};  // op 48's; 0: follows `now`
    std::atomic<std::uint32_t> end_code{kPending};
    std::atomic<std::uint64_t> end_runs{0};
    std::atomic<std::size_t> sub_ends_at_end{0};
    std::atomic<std::uint64_t> replaced{0};
    std::atomic<std::uint64_t> reopens{0};
    std::atomic<std::uint64_t> attempts{0};
    std::atomic<bool> carry{false};
    std::atomic<std::uint32_t> call_channel{kNoCall};  // op 54's, for the next event's handler
    std::atomic<std::uint32_t> call_code{kPending};
    std::atomic<std::uint64_t> call_value{0};
    std::mutex mu;
    std::optional<RouteLease> lease;
    std::shared_ptr<Subscription> sub;
};

class WatchModule final : public WatchModuleBase {
public:
    WatchModule(RouteSet set, bool all, std::string state_dir, std::vector<std::uint8_t> remote_endpoint)
        : set_(std::move(set)),
          all_(all),
          state_dir_(std::move(state_dir)),
          remote_endpoint_(std::move(remote_endpoint)),
          counters_(std::make_shared<Counters>()) {}

    Result<std::pair<std::uint64_t, std::string>> open_routes() {
        // The generated client's root and schema response (init checked them against the stand-in's).
        RouteRequest req = MeterModuleClient::route_request(all_ ? RouteCardinality::AllRuntimeVisible
                                                                  : RouteCardinality::Single);

        auto counters = counters_;
        auto opened = set_.open_route(req, [counters](ErrorCode ec) {
            Counters::bump(counters->ends, static_cast<std::uint32_t>(static_cast<int>(ec)));
        });
        if (!opened) return unexpected(std::move(opened).error());

        std::vector<std::string> ids;
        {
            std::lock_guard<std::mutex> lock(routes_mu_);
            for (auto& o : opened->routes) {
                const std::string rid = o.record.route_id;
                if (o.route) {
                    ids.push_back(rid);
                    routes_.push_back(RouteEntry{std::move(*o.route), rid});
                } else {
                    ids.push_back(rid + "!" + std::to_string(code_of(o.route.error())));
                }
            }
        }
        const std::uint64_t count = static_cast<std::uint64_t>(ids.size());
        if (opened->partial) ids.push_back("partial");
        std::string joined;
        for (std::size_t i = 0; i < ids.size(); ++i) {
            if (i > 0) joined += ' ';
            joined += ids[i];
        }
        return std::make_pair(count, std::move(joined));
    }

    void destroy() noexcept override {
        {
            std::lock_guard<std::mutex> lock(calls_mu_);
            calls_.clear();
        }
        {
            std::lock_guard<std::mutex> lock(subs_mu_);
            for (auto& s : subs_) {
                if (s) (void)s->unsubscribe();
            }
            subs_.clear();
        }
        {
            std::shared_ptr<Subscription> sub;
            {
                std::lock_guard<std::mutex> lock(lease_->mu);
                sub = std::move(lease_->sub);
                lease_->lease.reset();
            }
            if (sub) (void)sub->unsubscribe();
        }
        remote_.release();
        set_.close();

        // Write `watch.counts` summary in `state_dir_` (no-throw C stdio).
        const std::string path = state_dir_ + "/watch.counts";
        std::string summary = counters_->note();
        summary += '\n';
        summary += std::to_string(counters_->last.load(std::memory_order_seq_cst));
        summary += '\n';
        if (std::FILE* f = std::fopen(path.c_str(), "wb")) {
            (void)std::fwrite(summary.data(), 1, summary.size(), f);
            (void)std::fclose(f);
        }
    }

    Result<::watch::Probe_response> probe(Invocation&, const ::watch::Probe_request& req) override {
        switch (req.op) {
            case 1u: {
                auto r = open_routes();
                if (!r) return make_answer(code_of(r.error()), 0u, r.error().message.value_or(""));
                return make_answer(0u, r->first, r->second);
            }
            case 2u: {
                auto route = route_at(req.route);
                if (!route) return unexpected(std::move(route).error());
                MeterModuleClient client(*route);
                const std::uint64_t count = req.value > 0 ? req.value : 1u;
                std::uint64_t last_val = 0;
                std::string last_label;
                for (std::uint64_t i = 0; i < count; ++i) {
                    ::meter::Read_request mr;
                    mr.channel = req.channel;
                    auto resp = client.read(mr);
                    if (!resp) return make_answer(code_of(resp.error()), 0u, resp.error().message.value_or(""));
                    last_val = resp->reading.value;
                    last_label = resp->label;
                }
                return make_answer(0u, last_val, last_label);
            }
            case 3u:
                return prepared(req, /*cancel_first=*/false);
            case 4u: {
                auto slot = slot_at(req.slot);
                if (!slot) return unexpected(std::move(slot).error());
                std::lock_guard<std::mutex> lock((*slot)->call_mu);
                if ((*slot)->call.has_value()) (*slot)->call->cancel();
                return make_answer(0u, 0u, "");
            }
            case 5u: {
                auto slot = slot_at(req.slot);
                if (!slot) return unexpected(std::move(slot).error());
                std::optional<PreparedCall> taken;
                {
                    std::lock_guard<std::mutex> lock((*slot)->call_mu);
                    taken = std::move((*slot)->call);
                    (*slot)->call.reset();
                }
                if (taken.has_value()) taken->release();
                return make_answer(0u, 0u, "");
            }
            case 6u: {
                auto route = route_at(req.route);
                if (!route) return unexpected(std::move(route).error());
                auto sub = subscribe_changes(*route, counters_);
                if (!sub) return make_answer(code_of(sub.error()), 0u, "");
                auto box = std::make_shared<Subscription>(std::move(*sub));
                std::uint64_t idx = 0;
                {
                    std::lock_guard<std::mutex> lock(subs_mu_);
                    idx = static_cast<std::uint64_t>(subs_.size());
                    subs_.push_back(std::move(box));
                }
                return make_answer(0u, idx, "");
            }
            case 7u: {
                std::shared_ptr<Subscription> sub;
                {
                    std::lock_guard<std::mutex> lock(subs_mu_);
                    if (req.slot >= subs_.size()) {
                        return unexpected(Failure(ErrorCode::InvalidParams, "no subscription"));
                    }
                    sub = subs_[req.slot];
                }
                auto r = sub ? sub->unsubscribe() : Result<void>{};
                return make_answer(r ? 0u : code_of(r.error()), 0u, "");
            }
            case 8u:
                counters_->held.store(true, std::memory_order_seq_cst);
                return make_answer(0u, 0u, "");
            case 9u:
                counters_->held.store(false, std::memory_order_seq_cst);
                return make_answer(0u, 0u, "");
            case 10u: {
                auto rid = route_id_at(req.route);
                if (!rid) return unexpected(std::move(rid).error());
                auto r = set_.close_route(*rid);
                return make_answer(r ? 0u : code_of(r.error()), 0u, "");
            }
            case 11u: {
                auto rid = route_id_at(req.route);
                if (!rid) return unexpected(std::move(rid).error());
                auto r = set_.renew_route(*rid);
                if (!r) return make_answer(code_of(r.error()), 0u, "");
                return make_answer(0u, 0u, r->route_id);
            }
            case 12u: {
                auto reported = std::make_shared<std::atomic<std::uint32_t>>(0u);
                ::logos::runtime_control::Report_failure_request rreq;
                rreq.reason = "watch-" + std::to_string(req.value);
                auto prep = set_.prepare_rc_typed<::logos::runtime_control::Report_failure_request,
                                                  ::logos::runtime_control::Report_failure_response>(
                    "report_failure", rreq, std::nullopt,
                    [reported](Result<::logos::runtime_control::Report_failure_response> out) {
                        const std::uint32_t c = out ? 0u : code_of(out.error());
                        reported->store(c + 1u, std::memory_order_seq_cst);
                    });
                if (!prep) return make_answer(code_of(prep.error()), 0u, "");
                (void)prep->submit();
                while (reported->load(std::memory_order_seq_cst) == 0u) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                const std::uint32_t code = reported->load(std::memory_order_seq_cst) - 1u;
                prep->release();
                return make_answer(code, 0u, "");
            }
            case 13u:
                return make_answer(0u, counters_->last.load(std::memory_order_seq_cst), counters_->note());
            case 14u: {
                auto slot = slot_at(req.slot);
                if (!slot) return unexpected(std::move(slot).error());
                const std::uint32_t c = (*slot)->code.load(std::memory_order_acquire);
                if (c == kPending) return make_answer(kPending, 0u, "");
                std::string lbl;
                {
                    std::lock_guard<std::mutex> lock((*slot)->label_mu);
                    lbl = (*slot)->label;
                }
                return make_answer(c, (*slot)->value.load(std::memory_order_seq_cst), lbl);
            }
            case 15u: {
                std::optional<Route> taken;
                {
                    std::lock_guard<std::mutex> lock(routes_mu_);
                    if (req.route < routes_.size() && routes_[req.route].route.has_value()) {
                        taken = std::move(routes_[req.route].route);
                        routes_[req.route].route.reset();
                    }
                }
                if (!taken.has_value()) return unexpected(Failure(ErrorCode::InvalidParams, "no route"));
                taken->release();
                return make_answer(0u, 0u, "");
            }
            case 16u:
                return prepared(req, /*cancel_first=*/true);
            case 40u:
            case 41u:
            case 42u:
            case 43u:
            case 44u:
            case 45u:
            case 46u:
            case 49u:
            case 51u:
            case 52u:
            case 54u:
                return lease_op(req);
            case 48u:
                lease_->monotonic.store(req.value, std::memory_order_seq_cst);
                return make_answer(0u, 0u, "");
            case 50u:
                return make_answer(lease_->end_code.load(std::memory_order_seq_cst),
                                   lease_->end_runs.load(std::memory_order_seq_cst),
                                   "subends=" + std::to_string(lease_->sub_ends_at_end.load(std::memory_order_seq_cst)));
            default:
                return unexpected(Failure(ErrorCode::InvalidParams, "no op " + std::to_string(req.op)));
        }
    }

private:
    // [ROUTE-LEASE] The lease operations, each at the time `value` (Unix ms, the stage's clock; 0 keeps the last):
    // 40 opens the lease (value: its expires_at, note: its route id); 41 reads `channel` through `RouteLease::call`
    // with a deadline of `slot` ms (value: the reading, note: the route id after it); 42 is `renew_if_due` (value: the
    // expires_at after it); 43 subscribes on the lease's handle, carried by the hook when `route` is 1; 44 answers
    // `replaced=N reopens=N attempts=N` (value: expires_at); 45 renews the lease's route directly (value: the answer's
    // expires_at); 46 reads `channel` through a `MeterModuleClient` made from the lease (ROUTE-LEASE R9). 48 sets the
    // monotonic clock (0: it follows the wall clock); 49 closes the lease (route 0) or the route set (1), or releases the
    // remote binding (3); 50 answers the lease's own end (code 255: none yet; value: how often its callback ran; note:
    // `subends=N`, the subscription ends heard before the first); 51 is `renew_now` (value: the expires_at after it,
    // note: the route id); 52 is `left_ms` (value, or NOT_READY); 54 has the next event's handler read `channel`
    // through a client made from the lease (slot 1), and answers that read (slot 0; code 255: none yet).
    // With `remote:HEX` in `watch.cmd`, 40 first connects to that endpoint, and the lease is over that binding (R11).
    static void call_in_handler(LeaseProbe& probe) {
        const std::uint32_t channel = probe.call_channel.exchange(kNoCall, std::memory_order_seq_cst);
        if (channel == kNoCall) return;
        std::optional<RouteLease> lease;
        {
            std::lock_guard<std::mutex> lock(probe.mu);
            lease = probe.lease;
        }
        ::meter::Read_request mr;
        mr.channel = channel;
        auto resp = MeterModuleClient(*lease).read(mr);
        if (resp) probe.call_value.store(resp->reading.value, std::memory_order_seq_cst);
        probe.call_code.store(resp ? 0u : code_of(resp.error()), std::memory_order_seq_cst);
    }

    Result<::watch::Probe_response> lease_op(const ::watch::Probe_request& req) {
        if (req.value > 0 && req.op != 44u && req.op != 45u) lease_->now.store(req.value, std::memory_order_seq_cst);
        if (req.op == 40u) return open_lease();
        std::optional<RouteLease> held;
        {
            std::lock_guard<std::mutex> lock(lease_->mu);
            held = lease_->lease;
        }
        if (!held.has_value()) return unexpected(Failure(ErrorCode::InvalidParams, "no lease"));
        const RouteLease& lease = *held;
        const auto expires = [&] { return lease.expires_at().value_or(0u); };
        switch (req.op) {
            case 41u: {
                lease_->attempts.store(0, std::memory_order_seq_cst);
                ::meter::Read_request mr;
                mr.channel = req.channel;
                const std::optional<std::uint64_t> deadline =
                    req.slot > 0 ? std::optional<std::uint64_t>(req.slot) : std::nullopt;
                auto probe = lease_;
                auto resp = lease.call(
                    [&](const Route& r) {
                        probe->attempts.fetch_add(1, std::memory_order_seq_cst);
                        return MeterModuleClient(r).read(mr);
                    },
                    deadline);
                if (!resp) return make_answer(code_of(resp.error()), 0u, lease.runtime_route_id());
                return make_answer(0u, resp->reading.value, lease.runtime_route_id());
            }
            case 42u: {
                auto r = lease.renew_if_due();
                return make_answer(r ? 0u : code_of(r.error()), expires(), lease.runtime_route_id());
            }
            case 43u: {
                // 1: made through a client on the lease, which carries it (ROUTE-LEASE R6); 2: made on the current
                // handle and carried by the replacement hook; 0: left on that handle.
                lease_->carry.store(req.route == 2u, std::memory_order_seq_cst);
                Result<Subscription> sub = unexpected(Failure(ErrorCode::NotReady));
                if (req.route == 1u) {
                    sub = subscribe_changes(MeterModuleClient(lease), counters_,
                                            [probe = lease_] { call_in_handler(*probe); });
                } else {
                    auto route = lease.route();
                    if (!route) return make_answer(code_of(route.error()), 0u, "");
                    sub = subscribe_changes(*route, counters_);
                }
                if (!sub) return make_answer(code_of(sub.error()), 0u, "");
                std::shared_ptr<Subscription> old;
                {
                    std::lock_guard<std::mutex> lock(lease_->mu);
                    old = std::move(lease_->sub);
                    lease_->sub = std::make_shared<Subscription>(std::move(*sub));
                }
                if (old) (void)old->unsubscribe();
                return make_answer(0u, 0u, "");
            }
            case 44u: {
                const std::string note = "replaced=" + std::to_string(lease_->replaced.load()) +
                                         " reopens=" + std::to_string(lease_->reopens.load()) +
                                         " attempts=" + std::to_string(lease_->attempts.load());
                return make_answer(0u, expires(), note);
            }
            case 45u: {
                auto r = lease_set().renew_route(lease.runtime_route_id());
                if (!r) return make_answer(code_of(r.error()), 0u, "");
                return make_answer(0u, r->expires_at.value_or(0u), r->route_id);
            }
            case 49u:
                if (req.route == 0u) lease.close();
                if (req.route == 1u) set_.close();
                if (req.route == 3u) remote_.release();
                return make_answer(0u, 0u, "");
            case 51u: {
                auto r = lease.renew_now();
                return make_answer(r ? 0u : code_of(r.error()), expires(), lease.runtime_route_id());
            }
            case 52u: {
                const auto left = lease.left_ms();
                return left ? make_answer(0u, *left, "")
                            : make_answer(static_cast<std::uint32_t>(LOGOS_ERR_NOT_READY), 0u, "");
            }
            case 54u: {
                if (req.slot == 0u) {
                    return make_answer(lease_->call_code.load(std::memory_order_seq_cst),
                                       lease_->call_value.load(std::memory_order_seq_cst), "");
                }
                lease_->call_code.store(kPending, std::memory_order_seq_cst);
                lease_->call_channel.store(req.channel, std::memory_order_seq_cst);
                return make_answer(0u, 0u, "");
            }
            default: {  // 46
                ::meter::Read_request mr;
                mr.channel = req.channel;
                MeterModuleClient client(lease);
                auto resp = client.read(mr);
                if (!resp) return make_answer(code_of(resp.error()), 0u, lease.runtime_route_id());
                return make_answer(0u, resp->reading.value, lease.runtime_route_id());
            }
        }
    }

    // The route set the lease is made from: the remote binding's once there is one.
    const RouteSet& lease_set() const noexcept { return remote_ ? remote_.route_set() : set_; }

    Result<::watch::Probe_response> open_lease() {
        if (!remote_endpoint_.empty()) {
            auto remote = set_.connect_remote(remote_endpoint_,
                                              ::logos::sdk::gen::desc_logos_runtime_control::expected_rc_schema_root);
            if (!remote) return make_answer(code_of(remote.error()), 0u, remote.error().message.value_or(""));
            remote_ = std::move(*remote);
        }
        LeaseOptions options;
        auto probe = lease_;
        auto counters = counters_;
        options.clock = [probe] { return probe->now.load(std::memory_order_seq_cst); };
        options.monotonic = [probe] {
            const std::uint64_t set = probe->monotonic.load(std::memory_order_seq_cst);
            return set != 0u ? set : probe->now.load(std::memory_order_seq_cst);
        };
        options.on_end = [probe, counters](ErrorCode reason) {
            if (probe->end_runs.fetch_add(1, std::memory_order_seq_cst) != 0u) return;
            std::size_t heard = 0;
            for (const auto& n : counters->sub_ends) heard += static_cast<std::size_t>(n.load(std::memory_order_seq_cst));
            probe->sub_ends_at_end.store(heard, std::memory_order_seq_cst);
            probe->end_code.store(static_cast<std::uint32_t>(static_cast<int>(reason)), std::memory_order_seq_cst);
        };
        // [ROUTE-LEASE R6] Subscribe on the new handle, then end the old subscription.
        options.on_replaced = [probe, counters](const LeaseReplacement& r) {
            probe->replaced.fetch_add(1, std::memory_order_seq_cst);
            if (r.reopened) probe->reopens.fetch_add(1, std::memory_order_seq_cst);
            if (!probe->carry.load(std::memory_order_seq_cst)) return;
            auto sub = subscribe_changes(r.new_route, counters);
            if (!sub) return;
            std::shared_ptr<Subscription> old;
            {
                std::lock_guard<std::mutex> lock(probe->mu);
                old = std::move(probe->sub);
                probe->sub = std::make_shared<Subscription>(std::move(*sub));
            }
            if (old) (void)old->unsubscribe();
        };
        auto lease = lease_set().lease(MeterModuleClient::route_request(), std::move(options));
        if (!lease) return make_answer(code_of(lease.error()), 0u, lease.error().message.value_or(""));
        auto first = lease->route();
        if (!first) return make_answer(code_of(first.error()), 0u, first.error().message.value_or(""));
        {
            std::lock_guard<std::mutex> lock(lease_->mu);
            lease_->lease = *lease;
        }
        return make_answer(0u, lease->expires_at().value_or(0u), lease->runtime_route_id());
    }

    Result<Route> route_at(std::uint32_t idx) {
        std::lock_guard<std::mutex> lock(routes_mu_);
        if (idx >= routes_.size() || !routes_[idx].route.has_value()) {
            return unexpected(Failure(ErrorCode::InvalidParams, "no route " + std::to_string(idx)));
        }
        return *routes_[idx].route;
    }

    Result<std::string> route_id_at(std::uint32_t idx) {
        std::lock_guard<std::mutex> lock(routes_mu_);
        if (idx >= routes_.size()) {
            return unexpected(Failure(ErrorCode::InvalidParams, "no route " + std::to_string(idx)));
        }
        return routes_[idx].route_id;
    }

    Result<std::shared_ptr<CallSlot>> slot_at(std::uint32_t idx) {
        std::lock_guard<std::mutex> lock(calls_mu_);
        if (idx >= calls_.size()) return unexpected(Failure(ErrorCode::InvalidParams, "no slot"));
        return calls_[idx];
    }

    Result<::watch::Probe_response> prepared(const ::watch::Probe_request& req, bool cancel_first) {
        auto route = route_at(req.route);
        if (!route) return unexpected(std::move(route).error());
        MeterModuleClient client(*route);
        auto slot = std::make_shared<CallSlot>();
        std::uint64_t slot_idx = 0;
        {
            std::lock_guard<std::mutex> lock(calls_mu_);
            slot_idx = static_cast<std::uint64_t>(calls_.size());
            calls_.push_back(slot);
        }
        const std::optional<std::uint64_t> timeout = req.value > 0 ? std::optional<std::uint64_t>(req.value) : std::nullopt;
        auto counters = counters_;
        ::meter::Read_request mr;
        mr.channel = req.channel;
        auto prep = client.prepare_read(mr, timeout, [slot, counters](Result<::meter::Read_response> out) {
            std::uint32_t c = 0;
            if (out) {
                slot->value.store(out->reading.value, std::memory_order_seq_cst);
                {
                    std::lock_guard<std::mutex> lock(slot->label_mu);
                    slot->label = out->label;
                }
                c = 0u;
            } else {
                c = code_of(out.error());
            }
            Counters::bump(counters->done, c);
            slot->code.store(c, std::memory_order_release);
        });
        if (!prep) {
            const std::uint32_t c = code_of(prep.error());
            slot->code.store(c, std::memory_order_release);
            return make_answer(c, slot_idx, "");
        }
        if (cancel_first) prep->cancel();
        (void)prep->submit();
        {
            std::lock_guard<std::mutex> lock(slot->call_mu);
            slot->call = std::move(*prep);
        }
        return make_answer(0u, slot_idx, "");
    }

    RouteSet set_;
    bool all_ = false;
    std::string state_dir_;
    std::vector<std::uint8_t> remote_endpoint_;  // empty: the lease is over the module's own binding
    RemoteRuntimeControl remote_;                // op 40's, set once
    std::shared_ptr<Counters> counters_;
    std::shared_ptr<LeaseProbe> lease_ = std::make_shared<LeaseProbe>();
    std::mutex routes_mu_;
    std::vector<RouteEntry> routes_;
    std::mutex calls_mu_;
    std::vector<std::shared_ptr<CallSlot>> calls_;
    std::mutex subs_mu_;
    std::vector<std::shared_ptr<Subscription>> subs_;
};

}  // namespace

namespace logos {
namespace module LOGOS_SDK_HIDDEN {

::logos::sdk::Result<std::unique_ptr<WatchModuleBase>> create_watch_module(const ::logos::sdk::ModuleInit& init) {
    if (!init.state_dir.has_value() || init.state_dir->empty()) {
        return ::logos::sdk::unexpected(::logos::sdk::Failure(::logos::sdk::ErrorCode::InvalidParams, "no state directory"));
    }
    const std::string state_dir = *init.state_dir;
    const std::string cmd_path = state_dir + "/watch.cmd";

    std::FILE* f = std::fopen(cmd_path.c_str(), "rb");
    if (f == nullptr) {
        return ::logos::sdk::unexpected(::logos::sdk::Failure(::logos::sdk::ErrorCode::InvalidParams, "watch.cmd: cannot open"));
    }
    std::string text;
    char buf[1024];
    std::size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, n);
    (void)std::fclose(f);

    std::vector<std::string_view> lines;
    std::size_t pos = 0;
    while (pos <= text.size()) {
        const std::size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) {
            if (pos < text.size()) lines.push_back(trim_ws(std::string_view(text).substr(pos)));
            break;
        }
        lines.push_back(trim_ws(std::string_view(text).substr(pos, nl - pos)));
        pos = nl + 1;
    }
    if (lines.size() < 2) {
        return ::logos::sdk::unexpected(
            ::logos::sdk::Failure(::logos::sdk::ErrorCode::InvalidParams, "watch.cmd: a root and a schema"));
    }

    auto root_vec = parse_hex(lines[0]);
    if (!root_vec) return ::logos::sdk::unexpected(std::move(root_vec).error());
    auto schema = parse_hex(lines[1]);
    if (!schema) return ::logos::sdk::unexpected(std::move(schema).error());
    if (root_vec->size() != 32u) {
        return ::logos::sdk::unexpected(
            ::logos::sdk::Failure(::logos::sdk::ErrorCode::InvalidParams, "watch.cmd: a 32-byte root"));
    }
    if (schema->empty()) {
        return ::logos::sdk::unexpected(
            ::logos::sdk::Failure(::logos::sdk::ErrorCode::InvalidParams, "watch.cmd: non-empty schema"));
    }

    // [SPEC INTERFACE §5.1] The stand-in computes the root and schema response from its provider's
    // accepted surface (common's `schemaResponse`); the generated client must carry the same bytes.
    if (!std::equal(root_vec->begin(), root_vec->end(), MeterModuleClient::contract_root.begin(),
                    MeterModuleClient::contract_root.end()) ||
        !std::equal(schema->begin(), schema->end(), MeterModuleClient::schema_response.begin(),
                    MeterModuleClient::schema_response.end())) {
        return ::logos::sdk::unexpected(::logos::sdk::Failure(
            ::logos::sdk::ErrorCode::InvalidParams,
            "watch.cmd: the stand-in's root or schema response is not meter_module_client.hpp's"));
    }

    bool all = false;
    bool noopen = false;
    std::vector<std::uint8_t> remote_endpoint;
    constexpr std::string_view kRemote = "remote:";
    for (std::size_t i = 2; i < lines.size(); ++i) {
        if (lines[i] == "all") all = true;
        if (lines[i] == "noopen") noopen = true;
        if (lines[i].substr(0, kRemote.size()) == kRemote) {
            auto endpoint = parse_hex(lines[i].substr(kRemote.size()));
            if (!endpoint) return ::logos::sdk::unexpected(std::move(endpoint).error());
            remote_endpoint = std::move(*endpoint);
        }
    }

    auto set = ::logos::sdk::RouteSet::create(init.services);
    if (!set) {
        return ::logos::sdk::unexpected(
            ::logos::sdk::Failure(::logos::sdk::ErrorCode::Module, "Runtime Control binding unavailable"));
    }

    auto mod = std::make_unique<WatchModule>(std::move(set), all, state_dir, std::move(remote_endpoint));
    if (!noopen) {
        auto opened = mod->open_routes();
        if (!opened) {
            mod->destroy();
            return ::logos::sdk::unexpected(std::move(opened).error());
        }
    }
    return std::unique_ptr<WatchModuleBase>(std::move(mod));
}

}  // namespace module
}  // namespace logos
