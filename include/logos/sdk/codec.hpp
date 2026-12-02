// logos/sdk/codec.hpp: what generated `<stem>.hpp` code builds its types' codecs from (stepSDK-plan.md
// §4.1, §4.3; C2).
//
// - `Box<T>`: the owner of a value on a recursive by-value edge (the C mapping's `recursive` members),
//   which a C++ member cannot hold by value. It copies deeply; a moved-from box is valueless and may
//   only be assigned or destroyed, as C++26's `std::indirect`.
// - Coders: one type per kind of schema node, which a generated field, item or arm names (`Uint<T>`,
//   `Tstr`, `Bstr`, `List<E>`, `Ref<T>`, `Boxed<C>`, ...). Each has `type`, `scalar`, `read` and
//   `write`. A generated struct, choice or enum `T` specializes `Codec<T>`, which `Ref<T>` uses.
// - Decoding converts a value the schema has already checked (`decode` checks first), so a coder never
//   meets a value of the wrong shape. Encoding writes Logos deterministic CBOR: shortest heads,
//   definite lengths, and each map's fields in the encoding order the description carries; `encode`
//   then checks the bytes against the schema as the kit's `encodeChecked` does.
// - Both walk the value with their work on the heap, as the kit's `DecWork` and `EncWork` (nimrt), so a
//   value as deep as the depth limit costs no native stack. A container's read converts its scalars in
//   place and queues the rest; a container's write emits its head and queues its members, last first.
// - `wipe_typed` erases a marked value (INTERFACE §1.4.1) over the same walk: generated writes name
//   every member a value has, and in an erasing `EncWork` a coder zeroes its member instead of writing
//   it. No generated code knows of it.
#ifndef LOGOS_SDK_CODEC_HPP
#define LOGOS_SDK_CODEC_HPP

#include "abi.hpp"
#include "cbor.hpp"
#include "config.hpp"
#include "expected.hpp"
#include "guard.hpp"
#include "schema.hpp"
#include "wipe.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

LOGOS_SDK_BEGIN

template <class T>
class Box {
public:
    Box() : p_(new T()) {}
    Box(const T& v) : p_(new T(v)) {}
    Box(T&& v) : p_(new T(std::move(v))) {}
    Box(const Box& o) : p_(o.p_ ? new T(*o.p_) : nullptr) {}
    Box(Box&& o) noexcept : p_(o.p_) { o.p_ = nullptr; }
    Box& operator=(const Box& o) {
        if (this != &o) {
            T* n = o.p_ ? new T(*o.p_) : nullptr;
            delete p_;
            p_ = n;
        }
        return *this;
    }
    Box& operator=(Box&& o) noexcept {
        if (this != &o) {
            delete p_;
            p_ = o.p_;
            o.p_ = nullptr;
        }
        return *this;
    }
    ~Box() { delete p_; }

    T& operator*() noexcept { return *p_; }
    const T& operator*() const noexcept { return *p_; }
    T* operator->() noexcept { return p_; }
    const T* operator->() const noexcept { return p_; }
    bool valueless_after_move() const noexcept { return p_ == nullptr; }

    friend bool operator==(const Box& a, const Box& b) {
        if (a.p_ == nullptr || b.p_ == nullptr) return a.p_ == b.p_;
        return *a.p_ == *b.p_;
    }

private:
    T* p_;
};

// Why a typed decode or encode failed.
struct CodecError {
    enum class Kind : std::uint8_t {
        Cbor,      // the bytes are not one Logos deterministic-CBOR item (`cbor` says why)
        Schema,    // the value does not match the type's schema (`path` locates it)
    };
    Kind kind = Kind::Schema;
    std::optional<cbor::DecodeError> cbor;
    std::vector<cbor::Value> path;
};

namespace gen {

template <class T>
struct Codec;  // specialized by generated code for each struct, choice and enum

struct DecWork;
struct EncWork;

struct DecTask {
    void (*fn)(DecWork&, const cbor::Value&, void*);
    const cbor::Value* v;
    void* dst;
};

struct DecWork {
    std::vector<DecTask> tasks;
};

struct EncTask {
    void (*fn)(EncWork&, const void*);
    const void* src;
    std::string_view key;  // written first; a map field's
    bool keyed;
};

struct EncWork {
    explicit EncWork(std::vector<std::uint8_t>& out) : w(out) {}
    cbor::Writer w;
    std::vector<EncTask> tasks;
    bool erase = false;  // `wipe_typed`: the members are zeroed, and what `w` gets is thrown away
};

namespace detail {

template <class C>
void dec_step(DecWork& w, const cbor::Value& v, void* dst) {
    C::read(w, v, *static_cast<typename C::type*>(dst));
}

template <class C>
void enc_step(EncWork& w, const void* src) {
    C::write(w, *static_cast<const typename C::type*>(src));
}

inline void lit_step(EncWork& w, const void* src) {
    const schema::Lit& l = *static_cast<const schema::Lit*>(src);
    switch (l.kind) {
        case cbor::Kind::Uint: w.w.uint(l.arg); break;
        case cbor::Kind::Nint: w.w.nint(l.arg); break;
        case cbor::Kind::Bool: w.w.boolean(l.arg != 0); break;
        case cbor::Kind::Text: w.w.text(l.text); break;
        default: break;
    }
}

template <std::size_t N>
void tuple_head_step(EncWork& w, const void*) {
    w.w.array(N);
}

}  // namespace detail

// A member: converted in place when scalar, else queued.
template <class C>
void read_member(DecWork& w, const cbor::Value& v, typename C::type& dst) {
    if constexpr (C::scalar)
        C::read(w, v, dst);
    else
        w.tasks.push_back(DecTask{&detail::dec_step<C>, &v, &dst});
}

// Queues a member's write; members are queued last first.
template <class C>
void write_member(EncWork& w, const typename C::type& x) {
    w.tasks.push_back(EncTask{&detail::enc_step<C>, &x, {}, false});
}

template <class C>
void write_field(EncWork& w, std::string_view key, const typename C::type& x) {
    w.tasks.push_back(EncTask{&detail::enc_step<C>, &x, key, true});
}

inline void write_literal_field(EncWork& w, std::string_view key, const schema::Lit& l) {
    w.tasks.push_back(EncTask{&detail::lit_step, &l, key, true});
}

inline void write_literal_member(EncWork& w, const schema::Lit& l) {
    w.tasks.push_back(EncTask{&detail::lit_step, &l, {}, false});
}

inline void write_literal(EncWork& w, const schema::Lit& l) { detail::lit_step(w, &l); }

// [IMPL] A tuple of `N` items the C layout flattens into the members of the type holding it: its
// array head, queued after its items so that `run` writes it before them (and the key first, for a
// map field's value).
template <std::size_t N>
void write_tuple_field(EncWork& w, std::string_view key) {
    w.tasks.push_back(EncTask{&detail::tuple_head_step<N>, nullptr, key, true});
}

template <std::size_t N>
void write_tuple_member(EncWork& w) {
    w.tasks.push_back(EncTask{&detail::tuple_head_step<N>, nullptr, {}, false});
}

inline void run(DecWork& w) {
    while (!w.tasks.empty()) {
        const DecTask t = w.tasks.back();
        w.tasks.pop_back();
        t.fn(w, *t.v, t.dst);
    }
}

inline void run(EncWork& w) {
    while (!w.tasks.empty()) {
        const EncTask t = w.tasks.back();
        w.tasks.pop_back();
        if (t.keyed) w.w.text(t.key);
        t.fn(w, t.src);
    }
}

// In an erasing walk, zeroes the member and returns true. The walk began from a value that is not const.
template <class T>
bool erased(const EncWork& w, const T& x) noexcept {
    if (!w.erase) return false;
    wipe(const_cast<T&>(x));
    return true;
}

// The value of field `name` in a checked map, or null for an absent optional one.
inline const cbor::Value* field(const cbor::Value& v, std::string_view name) noexcept {
    for (const cbor::Entry& e : v.entries())
        if (e.key.is(cbor::Kind::Text) && e.key.text_view() == name) return &e.value;
    return nullptr;
}

// --- coders --------------------------------------------------------------------------------------

struct Bool {
    using type = bool;
    static constexpr bool scalar = true;
    static void read(DecWork&, const cbor::Value& v, bool& x) { x = v.as_bool(); }
    static void write(EncWork& w, const bool& x) {
        if (!erased(w, x)) w.w.boolean(x);
    }
};

template <class T>
struct Uint {
    static_assert(std::is_unsigned_v<T> && !std::is_same_v<T, bool>);
    using type = T;
    static constexpr bool scalar = true;
    static void read(DecWork&, const cbor::Value& v, T& x) { x = static_cast<T>(v.arg()); }
    static void write(EncWork& w, const T& x) {
        if (!erased(w, x)) w.w.uint(static_cast<std::uint64_t>(x));
    }
};

template <class T>
struct Int {
    static_assert(std::is_signed_v<T>);
    using type = T;
    static constexpr bool scalar = true;
    static void read(DecWork&, const cbor::Value& v, T& x) {
        // A checked Nint's argument n is at most the type's maximum, so -1 - n is in range.
        if (v.is(cbor::Kind::Uint))
            x = static_cast<T>(v.arg());
        else
            x = static_cast<T>(-1 - static_cast<std::int64_t>(v.arg()));
    }
    static void write(EncWork& w, const T& x) {
        if (erased(w, x)) return;
        const auto y = static_cast<std::int64_t>(x);
        if (y >= 0)
            w.w.uint(static_cast<std::uint64_t>(y));
        else
            w.w.nint(static_cast<std::uint64_t>(-1 - y));
    }
};

struct Tstr {
    using type = std::string;
    static constexpr bool scalar = true;
    static void read(DecWork&, const cbor::Value& v, std::string& x) { x.assign(v.text_view()); }
    static void write(EncWork& w, const std::string& x) {
        if (!erased(w, x)) w.w.text(x);
    }
};

struct Bstr {
    using type = std::vector<std::uint8_t>;
    static constexpr bool scalar = true;
    static void read(DecWork&, const cbor::Value& v, type& x) { x.assign(v.data().begin(), v.data().end()); }
    static void write(EncWork& w, const type& x) {
        if (!erased(w, x)) w.w.bytes(x);
    }
};

// An exact-size byte string.
template <std::size_t N>
struct BstrN {
    using type = std::array<std::uint8_t, N>;
    static constexpr bool scalar = true;
    static void read(DecWork&, const cbor::Value& v, type& x) {
        for (std::size_t i = 0; i < N; ++i) x[i] = v.data()[i];
    }
    static void write(EncWork& w, const type& x) {
        if (!erased(w, x)) w.w.bytes(std::span<const std::uint8_t>(x.data(), N));
    }
};

struct EmptyTuple {
    using type = std::tuple<>;
    static constexpr bool scalar = true;
    static void read(DecWork&, const cbor::Value&, std::tuple<>&) {}
    static void write(EncWork& w, const std::tuple<>&) { w.w.array(0); }
};

template <class E>
struct List {
    using type = std::vector<typename E::type>;
    static constexpr bool scalar = false;
    static void read(DecWork& w, const cbor::Value& v, type& x) {
        const std::vector<cbor::Value>& items = v.items();
        x.clear();
        x.resize(items.size());
        for (std::size_t i = 0; i < items.size(); ++i) read_member<E>(w, items[i], x[i]);
    }
    static void write(EncWork& w, const type& x) {
        w.w.array(x.size());
        for (std::size_t i = x.size(); i > 0; --i) write_member<E>(w, x[i - 1]);
    }
};

template <class T>
struct Ref {
    using type = T;
    static constexpr bool scalar = Codec<T>::scalar;
    static void read(DecWork& w, const cbor::Value& v, T& x) { Codec<T>::read(w, v, x); }
    static void write(EncWork& w, const T& x) {
        if constexpr (std::is_trivially_copyable_v<T>) {
            if (erased(w, x)) return;
        }
        Codec<T>::write(w, x);
    }
};

template <class C>
struct Boxed {
    using type = Box<typename C::type>;
    static constexpr bool scalar = false;
    static void read(DecWork& w, const cbor::Value& v, type& x) {
        if (x.valueless_after_move()) x = type();
        C::read(w, v, *x);
    }
    static void write(EncWork& w, const type& x) {
        if (w.erase && x.valueless_after_move()) return;
        C::write(w, *x);
    }
};

// [SPEC INTERFACE §5.1] `logos.error_code`, whose C type `logos_error_code_t` the interface listing
// declares by hand: the SDK's `ErrorCode`. Its arms are the literals 0 to 9 in order.
template <>
struct Codec<ErrorCode> {
    static_assert(LOGOS_OK == 0 && LOGOS_ERR_CANCELLED == 9);
    static constexpr bool scalar = true;
    static void read(DecWork&, const cbor::Value& v, ErrorCode& x) { x = static_cast<ErrorCode>(v.arg()); }
    static void write(EncWork& w, const ErrorCode& x) { w.w.uint(static_cast<std::uint64_t>(x)); }
};

}  // namespace gen

// --- typed entry points ---------------------------------------------------------------------------

// The schema node of a generated struct, choice or enum.
template <class T>
schema::At schema_of() noexcept {
    return gen::Codec<T>::at();
}

// Whether a decoded value is a valid `T`; on failure `path` locates the first offending item.
template <class T>
bool validate(const cbor::Value& v, std::vector<cbor::Value>& path, bool marked = false) {
    return schema::validate(schema_of<T>(), v, path, marked);
}

// [SPEC INTERFACE §1.4.1, G276] Zeroes what `x` holds, a moved-from value's own buffers included, and
// leaves it empty. For the SDK's copies of a marked method's payloads; what the module copied or was
// given by value is the module's.
template <class T>
void wipe_typed(T& x) noexcept {
    if constexpr (std::is_trivially_copyable_v<T>) {
        wipe(x);
    } else {
        std::vector<std::uint8_t> out;
        catch_all([&] {
            gen::EncWork w(out);
            w.erase = true;
            gen::Codec<T>::write(w, x);
            gen::run(w);
        });
        wipe(out);
    }
}

inline void wipe_typed(std::vector<std::uint8_t>& x) noexcept { wipe(x); }
inline void wipe_typed(cbor::Value& x) noexcept { x.wipe_tree(); }

template <class T, class E>
void wipe_typed(Expected<T, E>& x) noexcept {
    if (x) wipe_typed(*x);
}

// `wipe_typed` at the end of a scope, when the method's side is marked.
template <class T>
class WipeAtEnd {
public:
    WipeAtEnd(T& x, bool marked) noexcept : x_(marked ? &x : nullptr) {}
    WipeAtEnd(const WipeAtEnd&) = delete;
    WipeAtEnd& operator=(const WipeAtEnd&) = delete;
    ~WipeAtEnd() {
        if (x_ != nullptr) wipe_typed(*x_);
    }

private:
    T* x_;
};

// `wipe_typed` at the end of a scope that does not finish: erases what is built so far when a later part is
// refused or an allocation throws (INTERFACE §1.4.1, "partial processing on failure"; G276).
template <class T>
class EraseUnfinished {
public:
    explicit EraseUnfinished(T& x, bool marked = true) noexcept : x_(marked ? &x : nullptr) {}
    EraseUnfinished(const EraseUnfinished&) = delete;
    EraseUnfinished& operator=(const EraseUnfinished&) = delete;
    ~EraseUnfinished() {
        if (x_ != nullptr) wipe_typed(*x_);
    }
    void finished() noexcept { x_ = nullptr; }

private:
    T* x_;
};

namespace detail {

template <class T>
inline constexpr bool wiped_by_element = false;
template <class T, class A>
inline constexpr bool wiped_by_element<std::vector<T, A>> = !std::is_trivially_copyable_v<T>;
template <class T, std::size_t N>
inline constexpr bool wiped_by_element<std::array<T, N>> = !std::is_trivially_copyable_v<T>;

// Erases what it can of a value whose type the module chose: generated types and those `wipe` knows, also in an
// `Expected`, an `optional`, a vector or an array. The memory of any other type is its own destructor's.
template <class T>
void wipe_any(T& x) noexcept {
    if constexpr (requires { gen::Codec<T>::scalar; }) {
        wipe_typed(x);
    } else if constexpr (requires { x.has_value(); sizeof(*x); }) {
        if (x.has_value()) wipe_any(*x);
    } else if constexpr (wiped_by_element<T>) {
        for (auto& e : x) wipe_any(e);
    } else if constexpr (!std::is_same_v<T, std::vector<bool>> && requires { wipe(x); }) {
        wipe(x);
    }
}

}  // namespace detail

// Converts a value already checked against `T`'s schema.
template <class T>
T from_checked(const cbor::Value& v, bool marked = false) {
    T x{};
    EraseUnfinished unfinished(x, marked);
    gen::DecWork w;
    gen::Codec<T>::read(w, v, x);
    gen::run(w);
    unfinished.finished();
    return x;
}

// One Logos deterministic-CBOR item, checked against `T`'s schema, as a `T`.
template <class T>
Expected<T, CodecError> decode(std::span<const std::uint8_t> data, bool marked = false) {
    cbor::DecodeOptions o;
    o.keep_invalid_utf8 = true;
    auto v = cbor::decode(data, o);
    if (!v) {
        CodecError e;
        e.kind = CodecError::Kind::Cbor;
        e.cbor = v.error();
        return unexpected(std::move(e));
    }
    const WipeAtEnd wipe_v(*v, marked);
    CodecError e;
    if (!validate<T>(*v, e.path, marked)) return unexpected(std::move(e));
    T x = from_checked<T>(*v, marked);
    const WipeAtEnd<T> wipe_x(x, marked);  // moved from, but its own buffers may keep bytes
    return x;
}

// `x` as Logos deterministic CBOR, without the schema check.
template <class T>
std::vector<std::uint8_t> encode_unchecked(const T& x, bool marked = false) {
    std::vector<std::uint8_t> out;
    EraseUnfinished unfinished(out, marked);
    gen::EncWork w(out);
    gen::Codec<T>::write(w, x);
    gen::run(w);
    unfinished.finished();
    return out;
}

// `x` as Logos deterministic CBOR, checked against `T`'s schema (the kit's `encodeChecked`): a value
// outside it (a string out of its bounds, invalid UTF-8, a NUL, nesting past the depth limit) fails.
template <class T>
Expected<std::vector<std::uint8_t>, CodecError> encode(const T& x, bool marked = false) {
    std::vector<std::uint8_t> out = encode_unchecked(x, marked);
    EraseUnfinished unfinished(out, marked);
    cbor::DecodeOptions o;
    o.keep_invalid_utf8 = true;
    auto v = cbor::decode(out, o);
    CodecError e;
    if (!v) {
        e.kind = CodecError::Kind::Cbor;
        e.cbor = v.error();
        return unexpected(std::move(e));
    }
    const WipeAtEnd wipe_v(*v, marked);
    if (!validate<T>(*v, e.path, marked)) return unexpected(std::move(e));
    unfinished.finished();
    return out;
}

LOGOS_SDK_END

#endif  // LOGOS_SDK_CODEC_HPP
