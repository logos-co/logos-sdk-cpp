// The differential run's corpus (stepSDK-plan.md §3.6, Fable R9): inputs aimed at every rule the
// decoder checks, from a fixed seed, so every leg and the Nim kit read the same bytes. One hex input per
// line.
// - Values built item by item, each item now and then written against a rule: a head not in shortest
//   form, an indefinite length, map keys out of order or repeated, a tag, a float, a simple value, a
//   break where none belongs, reserved additional information, text that is not UTF-8, U+0000.
// - Those values mutated: a bit flipped, a byte inserted or deleted, the input cut short, a slice
//   repeated.
// - Random bytes.
// - Nesting at the depth limits, 128 and 1024, one below and one above, definite and indefinite, with
//   tags and scalars between the levels.
//
// Usage: diff_gen COUNT SEED > corpus.hex
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

struct Rng {
    std::uint64_t s;
    std::uint64_t next() {
        std::uint64_t z = (s += 0x9e3779b97f4a7c15ull);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
        return z ^ (z >> 31);
    }
    std::uint64_t below(std::uint64_t n) { return n == 0 ? 0 : next() % n; }
    bool one_in(std::uint64_t n) { return below(n) == 0; }
};

using Bytes = std::vector<std::uint8_t>;

struct Gen {
    Rng rng;

    // A head for `major` and `n`: shortest, or now and then a wider one than needed.
    void head(Bytes& out, std::uint8_t major, std::uint64_t n) {
        const auto m = static_cast<std::uint8_t>(major << 5);
        int width;  // 0: inline, 1, 2, 4, 8 bytes
        if (n < 24) width = 0;
        else if (n <= 0xff) width = 1;
        else if (n <= 0xffff) width = 2;
        else if (n <= 0xffffffffull) width = 4;
        else width = 8;
        if (rng.one_in(40) && width < 8) width = width == 0 ? 1 : width * 2;
        if (width == 0) {
            out.push_back(static_cast<std::uint8_t>(m | n));
            return;
        }
        const std::uint8_t ai = width == 1 ? 24 : width == 2 ? 25 : width == 4 ? 26 : 27;
        out.push_back(m | ai);
        for (int i = width - 1; i >= 0; --i) out.push_back(static_cast<std::uint8_t>(n >> (8 * i)));
    }

    std::uint64_t number() {
        static const std::uint64_t edges[] = {0,      1,          23,          24,          25,
                                              255,    256,        65535,       65536,       0xffffffffull,
                                              0x100000000ull, 0x7fffffffffffffffull, 0x8000000000000000ull, ~0ull};
        switch (rng.below(3)) {
            case 0: return edges[rng.below(sizeof edges / sizeof edges[0])];
            case 1: return rng.below(100);
            default: return rng.next() >> rng.below(64);
        }
    }

    void text_bytes(Bytes& s) {
        static const std::vector<Bytes> pieces = {
            {'a'},       {'z'},       {0x00},             {0xc3, 0xa9},       {0xe2, 0x82, 0xac},
            {0xf0, 0x9f, 0x98, 0x80}, {0xc3},             {0x80},             {0xc0, 0xaf},
            {0xe0, 0x80, 0xaf},       {0xed, 0xa0, 0x80}, {0xf4, 0x90, 0x80, 0x80}, {0xff},
            {0xf8, 0x88, 0x80, 0x80, 0x80},               {0xe1, 0x80},       {0xef, 0xbf, 0xbf},
        };
        const std::uint64_t n = rng.below(6);
        for (std::uint64_t i = 0; i < n; ++i) {
            // Mostly valid pieces, so most texts are valid and the invalid ones are near-misses.
            const Bytes& p = rng.one_in(6) ? pieces[rng.below(pieces.size())] : pieces[rng.below(6)];
            s.insert(s.end(), p.begin(), p.end());
        }
    }

    void string_item(Bytes& out, std::uint8_t major) {
        Bytes body;
        if (major == 3) {
            text_bytes(body);
        } else {
            const std::uint64_t n = rng.below(5);
            for (std::uint64_t i = 0; i < n; ++i) body.push_back(static_cast<std::uint8_t>(rng.next()));
        }
        if (rng.one_in(40)) {
            // Indefinite: chunks of the same major, now and then one of the other.
            out.push_back(static_cast<std::uint8_t>((major << 5) | 31));
            std::size_t at = 0;
            while (at < body.size()) {
                const std::size_t k = 1 + rng.below(body.size() - at);
                head(out, rng.one_in(30) ? static_cast<std::uint8_t>(5 - major) : major, k);
                out.insert(out.end(), body.begin() + static_cast<std::ptrdiff_t>(at),
                           body.begin() + static_cast<std::ptrdiff_t>(at + k));
                at += k;
            }
            out.push_back(0xff);
            return;
        }
        head(out, major, body.size());
        out.insert(out.end(), body.begin(), body.end());
    }

    void odd_item(Bytes& out) {
        switch (rng.below(9)) {
            case 0: head(out, 6, number() % 300); item(out, 1); break;    // a tag
            case 1: out.insert(out.end(), {0xf9, 0x3c, 0x00}); break;    // half float
            case 2: out.insert(out.end(), {0xfa, 0x47, 0xc3, 0x50, 0x00}); break;
            case 3: out.insert(out.end(), {0xfb, 0x3f, 0xf1, 0x99, 0x99, 0x99, 0x99, 0x99, 0x9a}); break;
            case 4: out.push_back(static_cast<std::uint8_t>(0xe0 | rng.below(24))); break;  // simple 0-23
            case 5: out.push_back(0xf8); out.push_back(static_cast<std::uint8_t>(rng.below(256))); break;
            case 6: out.push_back(0xff); break;                           // a stray break
            case 7: out.push_back(static_cast<std::uint8_t>((rng.below(8) << 5) | (28 + rng.below(3)))); break;
            default: out.push_back(static_cast<std::uint8_t>((rng.below(7) << 5) | 31)); break;  // indefinite head
        }
    }

    void item(Bytes& out, int depth) {
        if (rng.one_in(25)) {
            odd_item(out);
            return;
        }
        const std::uint64_t pick = depth <= 0 ? rng.below(5) : rng.below(8);
        switch (pick) {
            case 0: head(out, 0, number()); break;
            case 1: head(out, 1, number()); break;
            case 2: string_item(out, 2); break;
            case 3: string_item(out, 3); break;
            case 4: out.push_back(rng.one_in(2) ? 0xf4 : 0xf5); break;
            case 5:
            case 6: array(out, depth); break;
            default: map(out, depth); break;
        }
    }

    void array(Bytes& out, int depth) {
        const std::uint64_t n = rng.below(5);
        const bool indefinite = rng.one_in(30);
        if (indefinite) out.push_back(0x9f);
        else head(out, 4, n);
        for (std::uint64_t i = 0; i < n; ++i) item(out, depth - 1);
        if (indefinite) out.push_back(0xff);
    }

    void map(Bytes& out, int depth) {
        const std::uint64_t n = rng.below(5);
        std::vector<Bytes> keys;
        for (std::uint64_t i = 0; i < n; ++i) {
            Bytes k;
            if (rng.one_in(3)) head(k, 0, rng.below(30));
            else {
                Bytes t;
                const std::uint64_t len = rng.below(4);
                for (std::uint64_t j = 0; j < len; ++j) t.push_back(static_cast<std::uint8_t>('a' + rng.below(4)));
                head(k, 3, t.size());
                k.insert(k.end(), t.begin(), t.end());
            }
            keys.push_back(k);
        }
        // Sorted and unique, unless this map breaks the rule.
        if (!rng.one_in(10)) {
            std::sort(keys.begin(), keys.end());
            keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
        }
        const bool indefinite = rng.one_in(30);
        if (indefinite) out.push_back(0xbf);
        else head(out, 5, keys.size());
        for (const Bytes& k : keys) {
            out.insert(out.end(), k.begin(), k.end());
            if (!(indefinite && rng.one_in(20))) item(out, depth - 1);  // now and then a key with no value
        }
        if (indefinite) out.push_back(0xff);
    }

    Bytes value() {
        Bytes out;
        item(out, static_cast<int>(rng.below(5)));
        if (rng.one_in(30)) item(out, 1);  // trailing bytes
        return out;
    }

    void mutate(Bytes& b) {
        const std::uint64_t kind = rng.below(5);
        if (b.empty()) {
            b.push_back(static_cast<std::uint8_t>(rng.next()));
            return;
        }
        const std::size_t at = rng.below(b.size());
        switch (kind) {
            case 0: b[at] ^= static_cast<std::uint8_t>(1u << rng.below(8)); break;
            case 1: b.insert(b.begin() + static_cast<std::ptrdiff_t>(at), static_cast<std::uint8_t>(rng.next())); break;
            case 2: b.erase(b.begin() + static_cast<std::ptrdiff_t>(at)); break;
            case 3: b.resize(at); break;
            default: {
                const std::size_t k = 1 + rng.below(b.size() - at);
                Bytes slice(b.begin() + static_cast<std::ptrdiff_t>(at), b.begin() + static_cast<std::ptrdiff_t>(at + k));
                b.insert(b.begin() + static_cast<std::ptrdiff_t>(at), slice.begin(), slice.end());
            }
        }
    }

    Bytes nested(std::size_t levels) {
        Bytes out;
        std::vector<bool> open;  // true: an indefinite container left open
        for (std::size_t i = 0; i < levels; ++i) {
            if (rng.one_in(50)) head(out, 6, rng.below(30));  // a tag between levels
            const bool ind = rng.one_in(8);
            const bool is_map = rng.one_in(3);
            if (is_map) {
                if (ind) out.push_back(0xbf);
                else out.push_back(0xa1);
                out.push_back(0x61);  // key "a"
                out.push_back('a');
            } else {
                if (ind) out.push_back(0x9f);
                else out.push_back(rng.one_in(4) ? 0x82 : 0x81);
                if (!ind && out.back() == 0x82) out.push_back(0x00);  // a scalar beside the next level
            }
            open.push_back(ind);
        }
        out.push_back(rng.one_in(2) ? 0x80 : 0x00);
        for (std::size_t i = open.size(); i-- > 0;)
            if (open[i]) out.push_back(0xff);
        return out;
    }
};

void put(const Bytes& b) {
    static const char* digits = "0123456789abcdef";
    std::string s;
    s.reserve(b.size() * 2 + 1);
    for (std::uint8_t x : b) {
        s.push_back(digits[x >> 4]);
        s.push_back(digits[x & 15]);
    }
    s.push_back('\n');
    std::fwrite(s.data(), 1, s.size(), stdout);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        std::fprintf(stderr, "usage: diff_gen COUNT SEED\n");
        return 2;
    }
    const long count = std::strtol(argv[1], nullptr, 10);
    Gen g{Rng{std::strtoull(argv[2], nullptr, 10)}};
    long written = 0;
    // Nesting at both limits.
    for (std::size_t levels : {126u, 127u, 128u, 129u, 130u, 1022u, 1023u, 1024u, 1025u, 1026u}) {
        for (int k = 0; k < 20; ++k) {
            put(g.nested(levels));
            ++written;
        }
    }
    while (written < count) {
        const std::uint64_t pick = g.rng.below(10);
        Bytes b;
        if (pick < 5) {
            b = g.value();
        } else if (pick < 9) {
            b = g.value();
            const std::uint64_t n = 1 + g.rng.below(3);
            for (std::uint64_t i = 0; i < n; ++i) g.mutate(b);
        } else {
            const std::uint64_t n = g.rng.below(24);
            for (std::uint64_t i = 0; i < n; ++i) b.push_back(static_cast<std::uint8_t>(g.rng.next()));
        }
        put(b);
        ++written;
    }
    return 0;
}
