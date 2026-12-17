// logos/sdk/cbor.hpp: Logos deterministic CBOR (INTERFACE §4.4, §4.5), the SDK's own codec [G619].
//
// The decoder is the kit's `cbor/decode.nim` at ce16e2e with its strict options only, rule for rule
// and in the same order, so the two give the same verdict at the same offset (the differential run in
// `tests/` holds them to it):
// 1. well-formedness (RFC 8949 Appendix C), indefinite lengths included, so a malformed item is
//    malformed wherever it occurs, and the depth limit before any descent (INTERFACE §4.5.1);
// 2. decoding under the deterministic rules (INTERFACE §4.4): shortest arguments, definite lengths,
//    map keys sorted by their encoded bytes with no duplicates, major types 0 to 5 plus `false` and
//    `true` only. Floating-point items, tags, `null`, `undefined` and every other simple value are
//    refused as non-deterministic (INTERFACE §4.4 item 5; G38).
// Text that is not UTF-8 is its own verdict (INTERFACE §4.5). With `keep_invalid_utf8` the decoder
// keeps it and marks it instead, so the validator can refuse it with a path (stepSDK-plan.md §3.2).
// U+0000 is valid UTF-8 and is kept: the validator refuses it in a `tstr` (INTERFACE l.476).
//
// A decode that fails, or throws, wipes the partial tree it built (G276): nothing above it saw the
// tree, which may hold payload bytes.
//
// The encoder writes the canonical encoding: shortest heads, definite lengths, map entries in
// encoded-key order. Generated encoders (C2) write fields in a precomputed order through `Writer`.
#ifndef LOGOS_SDK_CBOR_HPP
#define LOGOS_SDK_CBOR_HPP

#include "config.hpp"
#include "expected.hpp"
#include "utf8.hpp"
#include "wipe.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

LOGOS_SDK_BEGIN
namespace cbor {

// The SDK's `wipe` overloads, visible beside `wipe(Value&)` below.
using ::logos::sdk::wipe;

// [IMPL; G59] The payload-depth limit, as the kit's: 1024 by default, never below the 128
// INTERFACE §4.5.1 requires. No author setting (stepSDK-plan.md §3.6).
inline constexpr std::size_t kDefaultMaxDepth = 1024;
inline constexpr std::size_t kMinMaxDepth = 128;

enum class ErrorKind : std::uint8_t {
    Malformed,         // not a single well-formed CBOR data item
    NonDeterministic,  // well-formed, but outside INTERFACE §4.4
    InvalidUtf8,       // a text string that is not UTF-8 (INTERFACE §4.5)
    TooDeep,           // arrays and maps nested deeper than the limit
};

constexpr std::string_view name(ErrorKind k) noexcept {
    switch (k) {
        case ErrorKind::Malformed: return "malformed-cbor";
        case ErrorKind::NonDeterministic: return "non-deterministic-cbor";
        case ErrorKind::InvalidUtf8: return "invalid-utf8";
        case ErrorKind::TooDeep: return "too-deep";
    }
    return {};
}

struct DecodeError {
    ErrorKind kind;
    std::size_t offset;  // the offending item's first byte
    const char* what;    // static text
};

struct DecodeOptions {
    std::size_t max_depth = kDefaultMaxDepth;
    bool keep_invalid_utf8 = false;
};

enum class Kind : std::uint8_t { Uint, Nint, Bytes, Text, Array, Map, Bool };

struct Entry;

// One decoded data item. A negative integer is held as its argument n, standing for -1 - n.
// Member functions that make or drop a `Value` are defined after `Entry`, which they need complete.
class Value {
public:
    Value() = default;
    Value(const Value&);
    Value(Value&&) noexcept;
    Value& operator=(const Value&);
    Value& operator=(Value&&) noexcept;
    ~Value();

    static Value uint(std::uint64_t n);
    static Value nint(std::uint64_t n);
    static Value boolean(bool b);
    static Value bytes(std::span<const std::uint8_t> b);
    static Value bytes(std::vector<std::uint8_t> b);
    static Value text(std::string_view s);
    static Value text_bytes(std::span<const std::uint8_t> b, bool valid);
    static Value array(std::vector<Value> items);
    static Value map(std::vector<Entry> entries);

    Kind kind() const noexcept { return kind_; }
    bool is(Kind k) const noexcept { return kind_ == k; }

    // The integer argument (Uint, Nint) or 0/1 (Bool).
    std::uint64_t arg() const noexcept { return num_; }
    bool as_bool() const noexcept { return num_ != 0; }

    std::span<const std::uint8_t> data() const noexcept { return data_; }
    std::string_view text_view() const noexcept {
        return {reinterpret_cast<const char*>(data_.data()), data_.size()};
    }
    bool valid_utf8() const noexcept { return valid_utf8_; }

    const std::vector<Value>& items() const noexcept { return items_; }
    std::vector<Value>& items() noexcept { return items_; }
    const std::vector<Entry>& entries() const noexcept { return entries_; }
    std::vector<Entry>& entries() noexcept { return entries_; }

    // The value under a text key of a map, or null.
    const Value* find(std::string_view key) const noexcept;
    Value* find_mut(std::string_view key) noexcept;

    // [G276] Zeroes every byte and text string in the tree, then empties it (`wipe(Value&)`).
    void wipe_tree() noexcept;

    friend bool operator==(const Value& a, const Value& b);

private:
    friend struct Decoder;

    Value(Kind k, std::uint64_t n);

    Kind kind_ = Kind::Uint;
    bool valid_utf8_ = true;
    std::uint64_t num_ = 0;
    std::vector<std::uint8_t> data_;  // Bytes and Text
    std::vector<Value> items_;        // Array
    std::vector<Entry> entries_;      // Map, in encoded order
};

struct Entry {
    Value key;
    Value value;
};

namespace detail {

// Moves a node with children to `stack`, so that erasing or dropping a tree does not recurse. A node that there is
// no memory for stays where it is, and the caller goes a level deeper into it.
inline void keep_for_later(std::vector<Value>& stack, Value& node) noexcept {
    if (node.items().empty() && node.entries().empty()) return;
#if LOGOS_SDK_EXCEPTIONS
    try {
        stack.push_back(std::move(node));
    } catch (...) {
    }
#else
    stack.push_back(std::move(node));
#endif
}

}  // namespace detail

inline Value::Value(Kind k, std::uint64_t n) : kind_(k), num_(n) {}
inline Value::Value(const Value&) = default;
inline Value::Value(Value&&) noexcept = default;
inline Value& Value::operator=(const Value&) = default;
inline Value& Value::operator=(Value&&) noexcept = default;
inline Value::~Value() {
    if (items_.empty() && entries_.empty()) return;
    std::vector<Value> stack;
    auto push_children = [&](Value& node) {
        for (Value& i : node.items_) detail::keep_for_later(stack, i);
        node.items_.clear();  // one that could not be kept is dropped here, a level deeper
        for (Entry& e : node.entries_) {
            detail::keep_for_later(stack, e.key);
            detail::keep_for_later(stack, e.value);
        }
        node.entries_.clear();
    };
    push_children(*this);
    while (!stack.empty()) {
        Value cur = std::move(stack.back());
        stack.pop_back();
        push_children(cur);
    }
}

inline Value Value::uint(std::uint64_t n) { return Value(Kind::Uint, n); }
inline Value Value::nint(std::uint64_t n) { return Value(Kind::Nint, n); }
inline Value Value::boolean(bool b) { return Value(Kind::Bool, b ? 1 : 0); }

inline Value Value::bytes(std::span<const std::uint8_t> b) {
    Value v(Kind::Bytes, 0);
    v.data_.assign(b.begin(), b.end());
    return v;
}

inline Value Value::bytes(std::vector<std::uint8_t> b) {
    Value v(Kind::Bytes, 0);
    v.data_ = std::move(b);
    return v;
}

inline Value Value::text(std::string_view s) {
    Value v(Kind::Text, 0);
    v.data_.assign(s.begin(), s.end());
    v.valid_utf8_ = is_valid_utf8(s);
    return v;
}

inline Value Value::text_bytes(std::span<const std::uint8_t> b, bool valid) {
    Value v(Kind::Text, 0);
    v.data_.assign(b.begin(), b.end());
    v.valid_utf8_ = valid;
    return v;
}

inline Value Value::array(std::vector<Value> items) {
    Value v(Kind::Array, 0);
    v.items_ = std::move(items);
    return v;
}

inline Value Value::map(std::vector<Entry> entries) {
    Value v(Kind::Map, 0);
    v.entries_ = std::move(entries);
    return v;
}

inline const Value* Value::find(std::string_view key) const noexcept {
    if (kind_ != Kind::Map) return nullptr;
    for (const Entry& e : entries_) {
        if (e.key.kind_ == Kind::Text && e.key.text_view() == key) return &e.value;
    }
    return nullptr;
}

inline Value* Value::find_mut(std::string_view key) noexcept {
    if (kind_ != Kind::Map) return nullptr;
    for (Entry& e : entries_) {
        if (e.key.kind_ == Kind::Text && e.key.text_view() == key) return &e.value;
    }
    return nullptr;
}

inline bool operator==(const Value& a, const Value& b) {
    if (a.kind_ != b.kind_ || a.num_ != b.num_ || a.data_ != b.data_) return false;
    if (a.kind_ == Kind::Text && a.valid_utf8_ != b.valid_utf8_) return false;
    if (a.items_.size() != b.items_.size() || a.entries_.size() != b.entries_.size()) return false;
    for (std::size_t i = 0; i < a.items_.size(); ++i)
        if (!(a.items_[i] == b.items_[i])) return false;
    for (std::size_t i = 0; i < a.entries_.size(); ++i)
        if (!(a.entries_[i].key == b.entries_[i].key) || !(a.entries_[i].value == b.entries_[i].value))
            return false;
    return true;
}

inline void Value::wipe_tree() noexcept {
    wipe(data_);
    num_ = 0;
    if (items_.empty() && entries_.empty()) return;
    std::vector<Value> stack;
    auto child = [&](Value& c) {
        detail::keep_for_later(stack, c);
        c.wipe_tree();  // a leaf, one moved to `stack`, or one there is no memory for
    };
    auto drain = [&](Value& node) {
        wipe(node.data_);
        node.num_ = 0;
        for (Value& i : node.items_) child(i);
        node.items_.clear();
        for (Entry& e : node.entries_) {
            child(e.key);
            child(e.value);
        }
        node.entries_.clear();
    };
    drain(*this);
    while (!stack.empty()) {
        Value cur = std::move(stack.back());
        stack.pop_back();
        drain(cur);
    }
}

inline void wipe(Value& v) noexcept { v.wipe_tree(); }

namespace detail {

struct Head {
    std::uint8_t major;
    std::uint8_t ai;
    std::uint64_t arg;
    std::size_t next;  // the offset after the head
};

inline Expected<Head, DecodeError> read_head(std::span<const std::uint8_t> d, std::size_t pos) noexcept {
    if (pos >= d.size()) return unexpected(DecodeError{ErrorKind::Malformed, pos, "truncated"});
    const std::uint8_t ib = d[pos];
    const std::uint8_t major = ib >> 5, ai = ib & 0x1f;
    if (ai < 24 || ai == 31) return Head{major, ai, ai, pos + 1};
    if (ai >= 28) return unexpected(DecodeError{ErrorKind::Malformed, pos, "reserved additional information"});
    const std::size_t size = std::size_t{1} << (ai - 24);
    if (d.size() - pos - 1 < size) return unexpected(DecodeError{ErrorKind::Malformed, pos, "truncated head"});
    std::uint64_t arg = 0;
    for (std::size_t i = 1; i <= size; ++i) arg = (arg << 8) | d[pos + i];
    return Head{major, ai, arg, pos + 1 + size};
}

enum class WfKind : std::uint8_t { Definite, Indefinite, Chunks };

struct WfFrame {
    WfKind kind;
    std::uint64_t left;   // Definite
    std::uint64_t count;  // items seen, for an indefinite map
    bool is_map;
    std::uint8_t major;   // Chunks
};

// Pass 1: well-formedness, and the container depth limit.
inline Expected<void, DecodeError> check_well_formed(std::span<const std::uint8_t> d, const DecodeOptions& o) {
    std::vector<WfFrame> stack;
    std::size_t pos = 0;
    std::size_t containers = 0;
    bool tag_pending = false;  // the previous head was a tag, which holds no frame
    auto fail = [](ErrorKind k, std::size_t at, const char* what) {
        return Expected<void, DecodeError>(unexpected(DecodeError{k, at, what}));
    };
    while (true) {
        const std::size_t start = pos;
        auto hr = read_head(d, pos);
        if (!hr) return unexpected(hr.error());
        const Head h = *hr;
        pos = h.next;
        const bool after_tag = tag_pending;
        tag_pending = false;
        bool complete = true;
        bool break_here = false;
        if (!stack.empty() && stack.back().kind == WfKind::Chunks) {
            if (h.major == 7 && h.ai == 31) {
                break_here = true;
            } else if (h.major != stack.back().major || h.ai == 31) {
                return fail(ErrorKind::Malformed, start, "invalid chunk in indefinite string");
            }
        }
        if (!break_here) {
            switch (h.major) {
                case 0:
                case 1:
                    if (h.ai == 31) return fail(ErrorKind::Malformed, start, "indefinite integer");
                    break;
                case 2:
                case 3:
                    if (h.ai == 31) {
                        stack.push_back(WfFrame{WfKind::Chunks, 0, 0, false, h.major});
                        complete = false;
                    } else {
                        if (h.arg > static_cast<std::uint64_t>(d.size() - pos))
                            return fail(ErrorKind::Malformed, start, "truncated string");
                        pos += static_cast<std::size_t>(h.arg);
                    }
                    break;
                case 4:
                case 5: {
                    const bool is_map = h.major == 5;
                    if (containers + 1 > o.max_depth)
                        return fail(ErrorKind::TooDeep, start, "arrays and maps nested too deep");
                    if (h.ai == 31) {
                        stack.push_back(WfFrame{WfKind::Indefinite, 0, 0, is_map, 0});
                        ++containers;
                        complete = false;
                    } else {
                        const std::uint64_t left = is_map ? h.arg * 2 : h.arg;  // wraps as the kit's
                        if (is_map && h.arg > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
                            return fail(ErrorKind::Malformed, start, "truncated map");
                        if (left > static_cast<std::uint64_t>(d.size() - pos))
                            return fail(ErrorKind::Malformed, start, "truncated container");
                        if (left > 0) {
                            stack.push_back(WfFrame{WfKind::Definite, left, 0, is_map, 0});
                            ++containers;
                            complete = false;
                        }
                    }
                    break;
                }
                case 6:
                    if (h.ai == 31) return fail(ErrorKind::Malformed, start, "indefinite tag");
                    // Pass 2 refuses every tag, so its content takes the tag's slot: a chain of tags
                    // costs no memory and needs no bound (the kit's strict path).
                    tag_pending = true;
                    complete = false;
                    break;
                default:
                    if (h.ai == 31) {
                        if (stack.empty() || stack.back().kind != WfKind::Indefinite || after_tag)
                            return fail(ErrorKind::Malformed, start, "unexpected break");
                        break_here = true;
                    } else if (h.ai == 24 && h.arg < 32) {
                        return fail(ErrorKind::Malformed, start, "two-byte simple value below 32");
                    }
                    break;
            }
        }
        if (break_here) {
            const WfFrame f = stack.back();
            stack.pop_back();
            if (f.kind == WfKind::Indefinite) {
                --containers;
                if (f.is_map && f.count % 2 == 1)
                    return fail(ErrorKind::Malformed, start, "indefinite map with a key and no value");
            }
            complete = true;
        }
        // Close every container this item completes.
        while (complete && !stack.empty()) {
            WfFrame& top = stack.back();
            switch (top.kind) {
                case WfKind::Definite:
                    --top.left;
                    if (top.left == 0) {
                        stack.pop_back();
                        --containers;
                    } else {
                        complete = false;
                    }
                    break;
                case WfKind::Indefinite:
                    ++top.count;
                    complete = false;
                    break;
                case WfKind::Chunks:
                    complete = false;
                    break;
            }
        }
        if (complete && stack.empty()) break;
    }
    if (pos != d.size()) return fail(ErrorKind::Malformed, pos, "trailing bytes after the data item");
    return {};
}

}  // namespace detail

struct Decoder {
    struct Frame {
        Value node;
        std::size_t start;
        std::uint64_t left;
        Value key;
        std::size_t key_start = 0, key_end = 0;
        bool has_prev_key = false;
        std::size_t prev_key_start = 0, prev_key_end = 0;
    };

    std::vector<Frame> stack;
    Value item;
    bool has_item = false;

    Decoder() = default;
    Decoder(const Decoder&) = delete;
    Decoder& operator=(const Decoder&) = delete;
    ~Decoder() { wipe_all(); }

    // [G276] What an unfinished decode leaves: the open containers and the item being attached.
    void wipe_all() noexcept {
        for (Frame& f : stack) {
            wipe(f.node);
            wipe(f.key);
        }
        stack.clear();
        wipe(item);
        has_item = false;
    }

    // [G276] A container's capacity: its count, which pass 1 bounded by the bytes left, so it is
    // never grown (and never copied) while it fills.
    static std::size_t capped(std::uint64_t count, std::size_t room) noexcept {
        return static_cast<std::size_t>(std::min<std::uint64_t>(count, room));
    }

    Expected<Value, DecodeError> run(std::span<const std::uint8_t> d, const DecodeOptions& o) {
        std::size_t pos = 0;
        std::size_t containers = 0;
        auto fail = [](ErrorKind k, std::size_t at, const char* what) {
            return Expected<Value, DecodeError>(unexpected(DecodeError{k, at, what}));
        };
        while (true) {
            const std::size_t start = pos;
            auto hr = detail::read_head(d, pos);
            if (!hr) return unexpected(hr.error());
            const detail::Head h = *hr;
            pos = h.next;
            if (h.ai == 31) return fail(ErrorKind::NonDeterministic, start, "indefinite-length item");
            bool shortest;
            switch (h.ai) {
                case 24: shortest = h.arg >= 24; break;
                case 25: shortest = h.arg > 0xff; break;
                case 26: shortest = h.arg > 0xffff; break;
                case 27: shortest = h.arg > 0xffffffffull; break;
                default: shortest = true; break;
            }
            if (h.major != 7 && !shortest)
                return fail(ErrorKind::NonDeterministic, start, "argument not in shortest form");
            // Pass 1 already bounded the depth; this keeps pass 2 safe on its own.
            if ((h.major == 4 || h.major == 5) && containers + 1 > o.max_depth)
                return fail(ErrorKind::TooDeep, start, "arrays and maps nested too deep");
            if (h.major == 6) return fail(ErrorKind::NonDeterministic, start, "tag");  // §4.4 item 5
            has_item = false;
            switch (h.major) {
                case 0:
                    item = Value(Kind::Uint, h.arg);
                    has_item = true;
                    break;
                case 1:
                    item = Value(Kind::Nint, h.arg);
                    has_item = true;
                    break;
                case 2: {
                    const auto n = static_cast<std::size_t>(h.arg);
                    item = Value(Kind::Bytes, 0);
                    item.data_.assign(d.begin() + static_cast<std::ptrdiff_t>(pos),
                                      d.begin() + static_cast<std::ptrdiff_t>(pos + n));
                    has_item = true;
                    pos += n;
                    break;
                }
                case 3: {
                    const auto n = static_cast<std::size_t>(h.arg);
                    // Checked before the copy, so a refused text leaves none (G276).
                    const bool valid = is_valid_utf8(d.subspan(pos, n));
                    if (!valid && !o.keep_invalid_utf8)
                        return fail(ErrorKind::InvalidUtf8, start, "text string is not UTF-8");
                    item = Value(Kind::Text, 0);
                    item.data_.assign(d.begin() + static_cast<std::ptrdiff_t>(pos),
                                      d.begin() + static_cast<std::ptrdiff_t>(pos + n));
                    item.valid_utf8_ = valid;
                    has_item = true;
                    pos += n;
                    break;
                }
                case 4: {
                    Value node(Kind::Array, 0);
                    node.items_.reserve(capped(h.arg, d.size() - pos));
                    if (h.arg == 0) {
                        item = std::move(node);
                        has_item = true;
                    } else {
                        stack.push_back(Frame{std::move(node), start, h.arg, Value{}});
                        ++containers;
                    }
                    break;
                }
                case 5: {
                    Value node(Kind::Map, 0);
                    node.entries_.reserve(capped(h.arg, (d.size() - pos) / 2));
                    if (h.arg == 0) {
                        item = std::move(node);
                        has_item = true;
                    } else {
                        stack.push_back(Frame{std::move(node), start, h.arg * 2, Value{}});
                        ++containers;
                    }
                    break;
                }
                default:
                    switch (h.ai) {
                        case 25:
                        case 26:
                        case 27:
                            return fail(ErrorKind::NonDeterministic, start, "floating-point data item");
                        default:
                            if (h.arg == 20 || h.arg == 21) {
                                item = Value(Kind::Bool, h.arg == 21 ? 1 : 0);
                                has_item = true;
                            } else {
                                return fail(ErrorKind::NonDeterministic, start,
                                            "simple value other than false and true");
                            }
                    }
                    break;
            }
            std::size_t item_start = start;
            // Attach the finished item, then every container it completes.
            while (has_item) {
                if (stack.empty()) {
                    if (pos != d.size()) return fail(ErrorKind::Malformed, pos, "trailing bytes after the data item");
                    has_item = false;
                    return std::move(item);
                }
                Frame& top = stack.back();
                if (top.node.kind_ == Kind::Array) {
                    top.node.items_.push_back(std::move(item));
                } else if (top.left % 2 == 0) {
                    if (top.has_prev_key) {
                        const auto prev = d.subspan(top.prev_key_start, top.prev_key_end - top.prev_key_start);
                        const auto cur = d.subspan(item_start, pos - item_start);
                        const int order = compare(prev, cur);
                        if (order == 0) return fail(ErrorKind::NonDeterministic, item_start, "duplicate map key");
                        if (order > 0) return fail(ErrorKind::NonDeterministic, item_start, "map keys out of order");
                    }
                    top.key = std::move(item);
                    top.key_start = item_start;
                    top.key_end = pos;
                } else {
                    top.node.entries_.push_back(Entry{std::move(top.key), std::move(item)});
                    top.key = Value{};
                    top.has_prev_key = true;
                    top.prev_key_start = top.key_start;
                    top.prev_key_end = top.key_end;
                }
                item = Value{};
                --top.left;
                if (top.left == 0) {
                    item = std::move(top.node);
                    item_start = top.start;
                    stack.pop_back();
                    --containers;
                    has_item = true;
                } else {
                    has_item = false;
                }
            }
        }
    }

    // Bytewise lexicographic order, a shorter prefix first (the kit's `cmpBytes`).
    static int compare(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) noexcept {
        const std::size_t n = std::min(a.size(), b.size());
        if (n > 0) {
            const int c = std::memcmp(a.data(), b.data(), n);
            if (c != 0) return c < 0 ? -1 : 1;
        }
        if (a.size() == b.size()) return 0;
        return a.size() < b.size() ? -1 : 1;
    }
};

// Decodes exactly one data item. Accepts only the deterministic encoding of the value, so
// `encode(decode(d)) == d` on success.
inline Expected<Value, DecodeError> decode(std::span<const std::uint8_t> d, const DecodeOptions& o = {}) {
    if (auto wf = detail::check_well_formed(d, o); !wf) return unexpected(wf.error());
    Decoder dec;
    return dec.run(d, o);
}

// The encoder. `Writer` appends canonical heads and items to a byte vector; generated encoders use it
// directly, in their precomputed key order.
class Writer {
public:
    explicit Writer(std::vector<std::uint8_t>& out) : out_(out) {}

    void head(std::uint8_t major, std::uint64_t n) {
        room(9);
        const auto m = static_cast<std::uint8_t>(major << 5);
        if (n < 24) {
            out_.push_back(static_cast<std::uint8_t>(m | n));
        } else if (n <= 0xff) {
            out_.push_back(m | 24);
            out_.push_back(static_cast<std::uint8_t>(n));
        } else if (n <= 0xffff) {
            out_.push_back(m | 25);
            be(n, 2);
        } else if (n <= 0xffffffffull) {
            out_.push_back(m | 26);
            be(n, 4);
        } else {
            out_.push_back(m | 27);
            be(n, 8);
        }
    }
    void uint(std::uint64_t n) { head(0, n); }
    void nint(std::uint64_t n) { head(1, n); }  // the value -1 - n
    void boolean(bool b) {
        room(1);
        out_.push_back(b ? 0xf5 : 0xf4);
    }
    void bytes(std::span<const std::uint8_t> b) {
        head(2, b.size());
        room(b.size());
        out_.insert(out_.end(), b.begin(), b.end());
    }
    void text(std::string_view s) {
        head(3, s.size());
        room(s.size());
        out_.insert(out_.end(), s.begin(), s.end());
    }
    void array(std::uint64_t n) { head(4, n); }
    void map(std::uint64_t n) { head(5, n); }
    // Bytes that are encoded already, such as a text's after its head, or a map entry's key and value.
    void encoded(std::span<const std::uint8_t> b) {
        room(b.size());
        out_.insert(out_.end(), b.begin(), b.end());
    }

private:
    // [SPEC INTERFACE §1.4.1, G276] Grows the output itself and zeroes the block it leaves: the bytes
    // may be a marked payload's, and the vector's own growth frees them as they are.
    void room(std::size_t n) {
        const std::size_t need = out_.size() + n;
        if (need <= out_.capacity()) return;
        std::vector<std::uint8_t> bigger;
        bigger.reserve(need > 2 * out_.capacity() ? need : 2 * out_.capacity());
        bigger.assign(out_.begin(), out_.end());
        secure_zero(out_.data(), out_.size());
        out_.swap(bigger);
    }
    void be(std::uint64_t n, int bytes) {
        for (int i = bytes - 1; i >= 0; --i) out_.push_back(static_cast<std::uint8_t>(n >> (8 * i)));
    }
    std::vector<std::uint8_t>& out_;
};

inline void encode(const Value& v, std::vector<std::uint8_t>& out);

namespace detail {

struct EncodedEntry {
    std::vector<std::uint8_t> key, value;
};

// [G276] Wipes a map's encoded entries when the scope ends, the way a throw leaves it too: an allocation that
// fails part way frees the entries encoded so far (Fable's sec-a-cpp review §6 e).
struct WipeEntries {
    std::vector<EncodedEntry>& enc;
    ~WipeEntries() {
        for (EncodedEntry& e : enc) {
            wipe(e.key);
            wipe(e.value);
        }
    }
};

// [G276] Wipes `out` when the scope ends before `kept` is set: what a throw would free as it is.
struct WipeUnlessKept {
    std::vector<std::uint8_t>& out;
    bool kept = false;
    ~WipeUnlessKept() {
        if (!kept) wipe(out);
    }
};

}  // namespace detail

// The canonical encoding of `v`, appended to `out`. Map entries are sorted by their encoded keys.
inline void encode(const Value& v, std::vector<std::uint8_t>& out) {
    Writer w(out);
    switch (v.kind()) {
        case Kind::Uint: w.uint(v.arg()); break;
        case Kind::Nint: w.nint(v.arg()); break;
        case Kind::Bool: w.boolean(v.as_bool()); break;
        case Kind::Bytes: w.bytes(v.data()); break;
        case Kind::Text:
            // [G276] (A429-SC-09) Through the writer's growth, as every other item: the text may be a marked
            // payload's, kept as it came even when it is not UTF-8.
            w.head(3, v.data().size());
            w.encoded(v.data());
            break;
        case Kind::Array:
            w.array(v.items().size());
            for (const Value& i : v.items()) encode(i, out);
            break;
        case Kind::Map: {
            // [G276] The entries are encoded apart, into temporaries that may hold payload bytes: each is
            // encoded in place in `enc`, so the guard reaches it, also one half written when memory runs out.
            std::vector<detail::EncodedEntry> enc;
            const detail::WipeEntries guard{enc};
            enc.reserve(v.entries().size());
            for (const Entry& e : v.entries()) {
                enc.emplace_back();  // within the capacity reserved: it allocates nothing
                encode(e.key, enc.back().key);
                encode(e.value, enc.back().value);
            }
            std::sort(enc.begin(), enc.end(), [](const detail::EncodedEntry& a, const detail::EncodedEntry& b) {
                return Decoder::compare(a.key, b.key) < 0;
            });
            w.map(enc.size());
            for (const detail::EncodedEntry& e : enc) {
                w.encoded(e.key);  // (A429-SC-09) as the text above
                w.encoded(e.value);
            }
            break;
        }
    }
}

// The canonical encoding of `v`. [G276] If memory runs out part way, what was written is wiped before it is
// freed. (The form above appends to the caller's vector, which keeps what was written.)
inline std::vector<std::uint8_t> encode(const Value& v) {
    std::vector<std::uint8_t> out;
    detail::WipeUnlessKept guard{out};
    encode(v, out);
    guard.kept = true;
    return out;
}

}  // namespace cbor
LOGOS_SDK_END

#endif  // LOGOS_SDK_CBOR_HPP
