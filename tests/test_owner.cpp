// Owners and arenas (INTERFACE §2.4, §2.7, §2.7.1, §2.7.2; I72): an owner clears once, moves carry the
// right, a typed response resets as if by {0}, a dispatch buffer goes back to its instance's free, the
// provider's response buffers, and the call arena's blocks, failure path and cross-thread release.
#include <logos/sdk/arena.hpp>
#include <logos/sdk/owner.hpp>

#include "check.hpp"

#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace sdk = logos::sdk;

namespace {

struct Counter {
    int releases = 0;
    void* last = nullptr;
};

void count_release(void* state) {
    auto* c = static_cast<Counter*>(state);
    ++c->releases;
    c->last = state;
}

logos_response_owner_t counted(Counter& c) { return logos_response_owner_t{&c, &count_release}; }

// A typed call's outputs, as a renderer writes them (any C struct will do).
struct Outputs {
    const char* name;
    const std::uint8_t* blob;
    std::size_t blob_len;
    std::uint64_t n;
};

}  // namespace

TEST(an_owner_clears_once) {
    Counter c;
    {
        sdk::ResponseOwner o(counted(c));
        CHECK(!o.empty());
        o.clear();
        CHECK_EQ(c.releases, 1);
        CHECK(o.empty());
        o.clear();
        CHECK_EQ(c.releases, 1);
    }
    CHECK_EQ(c.releases, 1);
    {
        sdk::ResponseOwner o(counted(c));
    }
    CHECK_EQ(c.releases, 2);
    sdk::ResponseOwner empty;
    empty.clear();  // the empty owner releases nothing
    CHECK(empty.empty());
}

TEST(moves_carry_the_right) {
    Counter a, b;
    sdk::ResponseOwner x(counted(a));
    sdk::ResponseOwner y(std::move(x));
    CHECK(x.empty() && !y.empty());
    sdk::ResponseOwner z(counted(b));
    z = std::move(y);  // z's own right is released first
    CHECK_EQ(b.releases, 1);
    CHECK_EQ(a.releases, 0);
    logos_response_owner_t raw = z.release();
    CHECK(z.empty());
    CHECK(raw.state == &a);
    logos_response_owner_clear(&raw);
    CHECK_EQ(a.releases, 1);
}

TEST(out_writes_into_an_empty_owner) {
    Counter c;
    sdk::ResponseOwner o;
    *o.out() = counted(c);
    CHECK(!o.empty());
    o.clear();
    CHECK_EQ(c.releases, 1);
}

TEST(a_typed_response_resets_as_if_by_zero) {
    Counter c;
    sdk::TypedResponse<Outputs> r;
    CHECK(!r.holds());
    static const char kName[] = "x";
    *r.outputs_out() = Outputs{kName, nullptr, 0, 7};
    *r.owner_out() = counted(c);
    CHECK(r.holds());
    CHECK(r->n == 7 && r.get().name == kName);
    sdk::TypedResponse<Outputs> moved(std::move(r));
    CHECK(!r.holds() && r->name == nullptr && r->n == 0);
    CHECK(moved.holds() && moved->n == 7);
    moved.clear();
    CHECK_EQ(c.releases, 1);
    CHECK(!moved.holds() && moved->name == nullptr && moved->n == 0);
    moved.clear();
    CHECK_EQ(c.releases, 1);
}

namespace {

struct FakeModule {
    int frees = 0;
    void* last = nullptr;
};

void fake_free(logos_module_context_t* module, void* p) {
    auto* m = reinterpret_cast<FakeModule*>(module);
    ++m->frees;
    m->last = p;
}

}  // namespace

TEST(a_dispatch_buffer_goes_back_to_its_instance) {
    FakeModule m;
    std::uint8_t data[3] = {1, 2, 3};
    {
        sdk::DispatchBuffer b(reinterpret_cast<logos_module_context_t*>(&m), &fake_free, data, 3);
        CHECK_EQ(b.bytes().size(), std::size_t{3});
        sdk::DispatchBuffer c(std::move(b));
        CHECK(b.bytes().empty());
    }
    CHECK_EQ(m.frees, 1);
    CHECK(m.last == data);
    sdk::DispatchBuffer none;  // null is never passed to the free
    none.reset();
    CHECK_EQ(m.frees, 1);
}

TEST(store_and_free_a_response) {
    const std::vector<std::uint8_t> payload = {0xa1, 0x61, 0x61, 0x01};
    std::uint8_t* out = nullptr;
    std::size_t len = 0;
    auto r = sdk::store_response(payload, &out, &len);
    CHECK(r.has_value());
    CHECK(out != nullptr && len == 4);
    CHECK(std::memcmp(out, payload.data(), 4) == 0);
    CHECK(reinterpret_cast<std::uintptr_t>(out) % 16 == 0);
    sdk::free_response(out);
    sdk::free_response(nullptr);
    // An empty response is a buffer too, with length 0.
    std::uint8_t* e = nullptr;
    std::size_t elen = 9;
    CHECK(sdk::store_response({}, &e, &elen).has_value());
    CHECK(e != nullptr && elen == 0);
    // Freed on another thread (§2.8: the C allocator).
    std::thread t([e] { sdk::free_response(e); });
    t.join();
}

TEST(an_arena_allocates_zeroed_aligned_blocks) {
    const long before = sdk::testing::arena_blocks();
    {
        sdk::CallArena a;
        CHECK(a.empty());
        auto p = a.alloc(40);
        CHECK(p.has_value());
        if (p) {
            CHECK(reinterpret_cast<std::uintptr_t>(*p) % 16 == 0);
            const auto* b = static_cast<const std::uint8_t*>(*p);
            bool zero = true;
            for (int i = 0; i < 40; ++i) zero = zero && b[i] == 0;
            CHECK(zero);
        }
        auto t = a.text("hello");
        CHECK(t.has_value() && std::string(*t) == "hello");
        CHECK(!a.text(std::string_view("a\0b", 3)).has_value());
        const std::uint8_t* data = nullptr;
        std::size_t len = 99;
        CHECK(a.bytes({}, data, len).has_value());
        CHECK(data == sdk::CallArena::empty_storage() && len == 0);
        const std::uint8_t raw[2] = {7, 8};
        CHECK(a.bytes(raw, data, len).has_value());
        CHECK(len == 2 && data[0] == 7 && data[1] == 8);
        auto l0 = a.list<Outputs>(0);
        CHECK(l0.has_value() && static_cast<const void*>(*l0) == sdk::CallArena::empty_storage());
        auto l3 = a.list<Outputs>(3);
        CHECK(l3.has_value() && (*l3)[2].name == nullptr);
        auto bx = a.boxed<Outputs>();
        CHECK(bx.has_value() && (*bx)->n == 0);
        CHECK(!a.empty());
        CHECK_EQ(sdk::testing::arena_blocks() - before, 5L);
    }
    CHECK_EQ(sdk::testing::arena_blocks(), before);
}

TEST(an_arena_becomes_the_owner) {
    const long before = sdk::testing::arena_blocks();
    sdk::TypedResponse<Outputs> r;
    {
        sdk::CallArena a;
        auto name = a.text("name");
        CHECK(name.has_value());
        r.outputs_out()->name = *name;
        *r.owner_out() = a.owner();
        CHECK(a.empty());
    }
    CHECK(r.holds());
    CHECK_EQ(std::string(r->name), std::string("name"));
    CHECK_EQ(sdk::testing::arena_blocks() - before, 1L);
    // Cleared on another thread.
    std::thread t([&r] { r.clear(); });
    t.join();
    CHECK_EQ(sdk::testing::arena_blocks(), before);
    // An arena that allocated nothing gives the empty owner.
    sdk::CallArena nothing;
    const logos_response_owner_t o = nothing.owner();
    CHECK(o.state == nullptr && o.release == nullptr);
}

TEST(a_failed_allocation_releases_the_arena) {
    const long before = sdk::testing::arena_blocks();
    {
        sdk::CallArena a;
        CHECK(a.alloc(8).has_value());
        CHECK(a.alloc(8).has_value());
        sdk::testing::fail_arena_allocation(1);
        auto p = a.text("x");
        CHECK(!p.has_value());
        if (!p) CHECK(p.error().code == sdk::ErrorCode::Module);
        a.release();
        CHECK(a.empty());
        CHECK_EQ(sdk::testing::arena_blocks(), before);
    }
    sdk::CallArena huge;
    CHECK(!huge.alloc(SIZE_MAX).has_value());
    CHECK(!huge.list<std::uint64_t>(SIZE_MAX / 4).has_value());
    CHECK_EQ(sdk::testing::arena_blocks(), before);
}

TEST(distinct_owners_clear_concurrently) {
    const long before = sdk::testing::arena_blocks();
    std::vector<logos_response_owner_t> owners;
    for (int i = 0; i < 64; ++i) {
        sdk::CallArena a;
        for (int k = 0; k < 4; ++k) CHECK(a.alloc(32).has_value());
        owners.push_back(a.owner());
    }
    CHECK_EQ(sdk::testing::arena_blocks() - before, 256L);
    std::vector<std::thread> ts;
    for (int t = 0; t < 8; ++t)
        ts.emplace_back([&owners, t] {
            for (int i = t; i < 64; i += 8) logos_response_owner_clear(&owners[static_cast<std::size_t>(i)]);
        });
    for (auto& t : ts) t.join();
    CHECK_EQ(sdk::testing::arena_blocks(), before);
}
