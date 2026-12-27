// SPDX-License-Identifier: Apache-2.0
// Compile against the patched Connectivity header tree, without an Android checkout.
#include "bpf/J706fContract.h"

#include <algorithm>
#include <cassert>
#include <optional>
#include <vector>

using namespace android::bpf::j706f;

struct Definition {
    char pin_location[70] = {};
    unsigned type;
    bpf_attach_type attach_type = BPF_CGROUP_INET_INGRESS;
    bool optional = false;
    unsigned map_flags = 0;
    unsigned min_kver = kMinimum;
    unsigned max_kver = kEnd;
    int min_api_level_full = kPlatform;
    int max_api_level_full = kPlatform + 1;
    Definition(const char* pin, unsigned kind) : type(kind) {
        assert(strlen(pin) < sizeof(pin_location));
        strcpy(pin_location, pin);
    }
};

struct Section {
    std::optional<Definition> prog_def;
    std::vector<char> data = {1};
};

template <size_t M, size_t P>
static void checkManifest(const Map (&requiredMaps)[M], const Program (&requiredProgs)[P]) {
    std::vector<Definition> maps;
    std::vector<Section> progs;
    for (const auto& m : requiredMaps) {
        maps.emplace_back(m.pin, m.type);
        maps.back().map_flags = m.flags;
    }
    for (const auto& p : requiredProgs) {
        Definition d(p.pin, p.type);
        d.attach_type = p.attach;
        progs.push_back({d});
    }
    std::reverse(progs.begin(), progs.end());
    auto valid = [&] { return complete(maps, progs, requiredMaps, requiredProgs); };
    assert(valid());
    for (auto& p : progs) {
        auto saved = p;
        p.prog_def->optional = true;
        assert(!valid());
        p = saved;
        p.prog_def->min_kver--;
        assert(!valid());
        p = saved;
        p.prog_def->max_api_level_full++;
        assert(!valid());
        p = saved;
        p.prog_def->type = 0;
        assert(!valid());
        p = saved;
        p.prog_def->attach_type = BPF_CGROUP_SOCK_OPS;
        assert(!valid());
        p = saved;
        p.data.clear();
        assert(!valid());
        p = saved;
        p.prog_def.reset();
        assert(!valid());
        p = saved;
    }
    for (auto& m : maps) {
        auto saved = m;
        m.map_flags ^= BPF_F_MMAPABLE;
        assert(!valid());
        m = saved;
        m.type = 0;
        assert(!valid());
        m = saved;
        m.max_kver++;
        assert(!valid());
        m = saved;
        m.min_api_level_full--;
        assert(!valid());
        m = saved;
        memset(m.pin_location, 'x', sizeof(m.pin_location));
        assert(!valid());
        m = saved;
    }
    assert(valid());
    auto p0 = progs[0];
    progs[0] = progs[1];
    assert(!valid());
    progs[0] = p0;
    auto m0 = maps[0];
    maps[0] = maps[1];
    assert(!valid());
    maps[0] = m0;
    assert(valid());
    maps.pop_back();
    assert(!valid());
    maps.emplace_back(requiredMaps[M-1].pin, requiredMaps[M-1].type);
    maps.back().map_flags = requiredMaps[M-1].flags;
    assert(valid());
    progs.pop_back();
    assert(!valid());
}

int main() {
    constexpr const char* rev = "4.14.357.revanta.2026.12.13";
    assert(eligible(kMinimum, "4.14.357-revanta.2026.12.13", 37, 3700, "J706F", true, 4096, false));
    assert(eligible(kMinimum+1, "4.14.358-revanta.2026.01.1", 37, 3700, "J706F", true, 4096, false));
    assert(eligible(kMinimum, rev, 37, 3700, "J706F", true, 4096, false));
    assert(!eligible(kMinimum, rev, 37, 3700, "J706F", true, 4096, true));
    assert(!eligible(kMinimum, rev, 37, 3700, "J706F", false, 4096, false));
    assert(!eligible(kMinimum, rev, 37, 3700, "J706F", true, 16384, false));
    assert(!eligible(kMinimum, rev, 37, 3700, "other", true, 4096, false));
    assert(!eligible(kMinimum, rev, 36, 3700, "J706F", true, 4096, false));
    assert(!eligible(kMinimum, rev, 37, 3701, "J706F", true, 4096, false));
    assert(!eligible(kMinimum-1, "4.14.356.revanta.2026.12.13", 37, 3700, "J706F", true, 4096, false));
    assert(!eligible(kEnd, "4.15.0.revanta.2026.12.13", 37, 3700, "J706F", true, 4096, false));
    for (auto s : {"4.14.357", "4.14.357.revanta.2026.12.0", "4.14.357.revanta.2026.13.1",
                   "4.14.357--revanta.2026.12.1", "4.14.357-.revanta.2026.12.1",
                   "4.14.357_revanta.2026.12.1", "4.14.357revanta.2026.12.1",
                   "4.14.358-revanta.2026.12.1", "4.14.357-revanta.2026.12",
                   "4.14.357-revanta.2026.001.1", "4.14.357-revanta.2026.00.1",
                   "4.14.357-revanta.2026.12.0", "4.14.357-revanta.2026.12.1-dirty",
                   "4.14.357-revanta.26.12.1", "4.14.357-revanta-2026.12.1",
                   "4.14.357.revanta.2026.12.1+", "5.10.357.revanta.2026.12.13"}) {
        assert(!eligible(kMinimum, s, 37, 3700, "J706F", true, 4096, false));
    }
    checkManifest(kNetdMaps, kNetdPrograms);
    checkManifest(kOffloadMaps, kOffloadPrograms);
    unsigned netdTyped = 0, offloadTyped = 0;
    for (const auto& map : kNetdMaps) netdTyped += requiresMapBtf(map.pin);
    for (const auto& map : kOffloadMaps) offloadTyped += requiresMapBtf(map.pin);
    assert(netdTyped == 32 && offloadTyped == 8);
    assert(requiresMapBtf("/sys/fs/bpf/netd_shared/map_netd_sk_storage"));
    assert(requiresMapBtf("/sys/fs/bpf/netd_shared/map_netd_lock_array_test_map"));
    assert(!requiresMapBtf("/sys/fs/bpf/netd_shared/map_netd_packet_trace_ringbuf"));
    assert(!requiresMapBtf("/sys/fs/bpf/tethering/map_offload_tether_dev_map"));
    bpf_btf_info object = {};
    object.id = 5;
    bpf_map_info map = {};
    map.btf_id = 5;
    map.btf_key_type_id = 7;
    map.btf_value_type_id = 9;
    assert(mapBtfMatches(object, 16, map, 76, 7, 9));
    assert(!mapBtfMatches(object, 15, map, 76, 7, 9));
    assert(!mapBtfMatches(object, 16, map, 75, 7, 9));
    assert(!mapBtfMatches(object, 16, map, 76, 0, 0));
    assert(!mapBtfMatches(object, 16, map, 76, 7, 8));
    assert(!mapBtfMatches(object, 16, map, 76, 6, 9));
    map.btf_id = 6;
    assert(!mapBtfMatches(object, 16, map, 76, 7, 9));
    map = {};
    assert(!mapBtfMatches(object, 16, map, 76, 7, 9));
    assert(!mapBtfMatches(object, 16, map, 76, 0, 0));
    assert(sameProgram(17, 17));
    assert(!sameProgram(17, 18) && !sameProgram(-1, -1) && !sameProgram(0, 0));
    puts("PASS J706F object profiles, mandatory metadata, endpoint identity and negative controls");
}
