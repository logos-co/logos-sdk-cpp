// tests/c2/link_a.cpp, link_b.cpp: every golden in two translation units of one program, so a
// definition that is not inline, or one that differs between them, fails to link or to run; and an
// inline table is one object in the program.
#include "goldens.hpp"
#include <logos/sdk/consumer.hpp>

#include <cstddef>

std::size_t c2_documents_b();
const void* c2_common_b();

std::size_t c2_documents_a() {
    std::size_t n = 0;
#define C2_COUNT(stem, file) n += ::logos::sdk::gen::desc_##stem::documents.size();
    LOGOS_C2_DESCRIPTIONS(C2_COUNT)
#undef C2_COUNT
    return n;
}

namespace {
bool check_renew_route_response_wire_alignment() {
    using namespace ::logos::sdk;
    using namespace ::logos::runtime_control;
    auto make_base = [] {
        Renew_route_response resp;
        auto& mod_addr = resp.route.consumer.arm.emplace<1>();
        mod_addr.module_instance_id = "consumer-inst-1";
        mod_addr.runtime_instance_id = "runtime-1";
        resp.route.target_provider.provider = "provider-1";
        resp.route.route = "r-wire";
        resp.route.module = "meter_module";
        resp.route.state = Route_state::Ready;
        resp.route.expires_at = 2000000u;
        return resp;
    };
    {
        auto enc = encode(make_base());
        if (!enc) return false;
        auto dec = detail::parse_renew_response(*enc);
        if (!dec || dec->session.has_value() || dec->has_invocation) return false;
    }
    {
        auto resp = make_base();
        resp.session.emplace();
        auto& cont = resp.session->arm.emplace<0>();
        cont.revision = 7u;
        cont.expires_at = 1900000u;
        cont.valid_for_ms = 60000u;
        auto enc = encode(resp);
        if (!enc) return false;
        auto dec = detail::parse_renew_response(*enc);
        if (!dec || !dec->session.has_value() || dec->session->outcome != RenewalSessionOutcome::Continued ||
            dec->session->revision != 7u || dec->session->expires_at != 1900000u ||
            dec->session->valid_for_ms != 60000u) {
            return false;
        }
    }
    {
        auto resp = make_base();
        resp.session.emplace();
        resp.session->arm.emplace<1>();
        resp.route.invocation.emplace();
        auto& inv0 = resp.route.invocation->arm.emplace<0>();
        inv0.path = "/tmp/sock";
        inv0.ticket.fill(0xab);
        auto enc = encode(resp);
        if (!enc) return false;
        auto dec = detail::parse_renew_response(*enc);
        if (!dec || !dec->session.has_value() || dec->session->outcome != RenewalSessionOutcome::NotContinued ||
            !dec->has_invocation) {
            return false;
        }
    }
    {
        auto resp = make_base();
        resp.session.emplace();
        resp.session->arm.emplace<2>();
        auto enc = encode(resp);
        if (!enc) return false;
        auto dec = detail::parse_renew_response(*enc);
        if (!dec || !dec->session.has_value() || dec->session->outcome != RenewalSessionOutcome::Unconfirmed ||
            dec->has_invocation) {
            return false;
        }
    }
    return true;
}
}  // namespace

int main() {
    const void* common = &::logos::sdk::gen::doc_logos::document;
    return c2_documents_a() > 0 && c2_documents_a() == c2_documents_b() && common == c2_common_b() &&
                   check_renew_route_response_wire_alignment()
               ? 0
               : 1;
}
