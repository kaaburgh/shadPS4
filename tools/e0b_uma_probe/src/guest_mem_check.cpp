// SPDX-FileCopyrightText: 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
#include "guest_mem.h"
#include <cstdio>
#include <string>
#include <unistd.h>
#include <vector>

int main() {
    const auto page = static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
    if (!page || page > 65536) return 2;
    e0b::GuestMemory mem;
    std::string err;
    if (!mem.Create(4 * 1024 * 1024, 4 * 1024 * 1024, &err)) {
        std::fprintf(stderr, "FAIL create: %s\n", err.c_str());
        return 1;
    }
    auto* a = mem.Map(0, 0, page);
    auto* b = mem.Map(page, 0, page);
    a[0] = 0x31;
    if (b[0] != 0x31 || mem.Canonical(0)[0] != 0x31) return 1;
    b[page - 1] = 0x76;
    if (a[page - 1] != 0x76 || mem.Canonical(0)[page - 1] != 0x76) return 1;
    std::vector<std::pair<uint64_t, uint64_t>> pieces;
    if (!mem.Pieces(page, page, &pieces, &err) || pieces.size() != 1 ||
        pieces[0].first != 0 || pieces[0].second != page) return 1;
    mem.Unmap(page, page);
    if (mem.Pieces(page, page, &pieces, &err)) return 1;
    auto* c = mem.Map(page, page, page);
    c[0] = 0x58;
    if (a[0] != 0x31 || mem.Canonical(page)[0] != 0x58) return 1;
    std::puts("PASS: CPU aliases, unmap and remap");
    return 0;
}
