// SPDX-License-Identifier: GPL-2.0-or-later
// picks.h and address_map.h without the game: the flat search against a plain map under random inserts, removals and switch changes; the settings lookup from many threads at once.
// clang++ -std=c++23 -O2 -Igpu tests/test_picks.cpp -o test_picks && ./test_picks   (Linux: add -fsanitize=thread or address)
#include <cstdio>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include "native/address_map.h"

int main() {
    using namespace Core;
    int bad = 0;
    std::uint64_t searches = 0;
    { // the same answers as a plain map, whatever was put in and taken out before, with the switch changed in between
        std::mt19937_64 r{85};
        AddressMap<std::unique_ptr<int>> ours;
        std::map<std::uint64_t, int> plain;
        for (int step = 0; step < 400000; ++step) {
            if (step % 1000 == 0) {
                Picks::bits.store(r() % 4 == 0 ? 0u : Picks::FlatBuffers | (r() % 2 ? Picks::Check : 0u));
            }
            const std::uint64_t a = (r() % 6000) * 256;
            const bool grow = plain.size() < 200 || (plain.size() < 4000 && r() % 100 < 52);
            if (r() % 8 == 0) {
                if (grow) {
                    const int v = static_cast<int>(r());
                    ours[a] = std::make_unique<int>(v), plain[a] = v;
                } else if (const auto it = ours.lower_bound(a); it != ours.end()) {
                    plain.erase(it->first), ours.erase(it);
                }
            }
            const std::uint64_t q = r() % (6100 * 256);
            const auto same = [&](auto o, auto p) { ++searches, bad += (o == ours.end()) != (p == plain.end()) || (p != plain.end() && (o->first != p->first || *o->second != p->second)); };
            same(ours.upper_bound(q), plain.upper_bound(q)), same(ours.find(a), plain.find(a));
            const auto p = plain.upper_bound(q);
            same(ours.AtOrBelow(q), p == plain.begin() ? plain.end() : std::prev(p));
        }
        std::size_t n = 0;
        for (auto p = plain.begin(); const auto& [k, v] : ours) ++n, bad += k != p->first || *v != p->second, ++p;
        bad += n != plain.size() || Picks::searches_different.load() != 0;
    }
    std::uint64_t asked = 0;
    { // every thread gets what getenv says, from the first call on
        static std::vector<std::string> names;
        for (int i = 0; i < 300; ++i) { // (more names than the table holds: the rest is asked every time)
            names.push_back("TLG_PICKS_TEST_" + std::to_string(i));
#ifdef _WIN32
            if (i % 3 != 0) _putenv_s(names.back().c_str(), std::to_string(i * 7).c_str());
#else
            if (i % 3 != 0) setenv(names.back().c_str(), std::to_string(i * 7).c_str(), 1);
#endif
        }
        Picks::bits.store(Picks::All);
        std::atomic<int> wrong{0}, go{0};
        std::vector<std::thread> t;
        for (int w = 0; w < 16; ++w) {
            t.emplace_back([&, w] {
                ++go;
                while (go.load() < 16) {}
                for (int k = 0; k < 200000; ++k) {
                    const int i = (k * 37 + w * 11) % 300;
                    const char* v = Picks::EnvOnce(names[static_cast<std::size_t>(i)].c_str());
                    wrong += i % 3 == 0 ? v != nullptr : v == nullptr || std::atoi(v) != i * 7;
                }
            });
        }
        for (auto& x : t) x.join();
        bad += wrong.load(), asked = 16 * 200000;
    }
    { // the wetness rule: exactly the records with a flag of 0x11 and one of 0x180 act
        std::uint8_t list[128 * 64]{};
        for (std::uint32_t f = 0; f < 512; ++f) {
            for (const std::uint32_t at : {0u, 1u, 127u}) {
                std::memset(list, 0, sizeof list), std::memcpy(list + 64 * at + 60, &f, 4);
                const bool acts = (f & 0x11) != 0 && (f & 0x180) != 0;
                bad += Picks::WetNoForceActs(reinterpret_cast<std::uint64_t>(list), 128) == acts;
                bad += !Picks::WetNoForceActs(reinterpret_cast<std::uint64_t>(list), at); // (records past the count are not looked at)
            }
        }
        bad += Picks::WetNoForceActs(reinterpret_cast<std::uint64_t>(list), 129) || Picks::WetNoForceActs(0, 1);
    }
    std::printf("%s: %llu searches, %llu settings asked by 16 threads, %d wrong\n", bad == 0 ? "PASS" : "FAIL", static_cast<unsigned long long>(searches), static_cast<unsigned long long>(asked), bad);
    return bad != 0;
}
