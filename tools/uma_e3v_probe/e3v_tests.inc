// SPDX-FileCopyrightText: 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
// Tests of e3v_probe.c (included there).

static uint64_t gtt_used(void) {
    FILE* f = fopen("/sys/class/drm/card0/device/mem_info_gtt_used", "r");
    unsigned long long v = 0;
    if (f) {
        if (fscanf(f, "%llu", &v) != 1)
            v = 0;
        fclose(f);
    }
    return v;
}
static uint64_t vram_used(void) {
    FILE* f = fopen("/sys/class/drm/card0/device/mem_info_vram_used", "r");
    unsigned long long v = 0;
    if (f) {
        if (fscanf(f, "%llu", &v) != 1)
            v = 0;
        fclose(f);
    }
    return v;
}
static uint64_t meminfo_kib(const char* key) {
    FILE* f = fopen("/proc/meminfo", "r");
    char line[256];
    unsigned long long v = 0;
    size_t kl = strlen(key);
    while (f && fgets(line, sizeof line, f))
        if (!strncmp(line, key, kl) && line[kl] == ':') {
            sscanf(line + kl + 1, "%llu", &v);
            break;
        }
    if (f)
        fclose(f);
    return v;
}
static uint64_t self_kib(const char* key) {
    FILE* f = fopen("/proc/self/status", "r");
    char line[256];
    unsigned long long v = 0;
    size_t kl = strlen(key);
    while (f && fgets(line, sizeof line, f))
        if (!strncmp(line, key, kl) && line[kl] == ':') {
            sscanf(line + kl + 1, "%llu", &v);
            break;
        }
    if (f)
        fclose(f);
    return v;
}

static int has_aliases(Region* r) { return r->kind != K_LOCAL || r->drm_fd >= 0; }

static void vma_flags_info(const char* name, void* addr) {
    // Reports the VmFlags of the VMA at addr (pf = VM_PFNMAP, io = VM_IO).
    FILE* f = fopen("/proc/self/smaps", "r");
    char line[512];
    int in = 0;
    while (f && fgets(line, sizeof line, f)) {
        unsigned long long s, e;
        if (sscanf(line, "%llx-%llx ", &s, &e) == 2 && strchr(line, ' ') && line[strspn(line, "0123456789abcdef")] == '-') {
            in = (uintptr_t)addr >= s && (uintptr_t)addr < e;
            continue;
        }
        if (in && !strncmp(line, "VmFlags:", 8)) {
            line[strcspn(line, "\n")] = 0;
            result(name, -2, "vmflags=\"%s\"", line + 9);
            break;
        }
    }
    if (f)
        fclose(f);
}

// C1: CPU write -> GPU read, many rounds, with no flush. The source page was read by the GPU in
// the previous round, and the CPU writes land in its own cache right before the submit.
static void t_cpu_to_gpu(Region* r) {
    const size_t src = 0, dst = 1 * MIB;
    uint32_t* s = (uint32_t*)(r->cpu + src);
    volatile uint32_t* d = (volatile uint32_t*)(r->cpu + dst);
    uint64_t bad = 0, bad_iters = 0;
    for (int it = 0; it < g_iters; ++it) {
        for (int i = 0; i < 1024; ++i)
            s[i] = (uint32_t)it * 2654435761u + i;
        cmd_begin();
        gpu_copy(r->gpu + src, r->gpu + dst, 4096, 1);
        cmd_end_host();
        submit_wait();
        uint64_t b = 0;
        for (int i = 0; i < 1024; ++i)
            b += d[i] != (uint32_t)it * 2654435761u + i;
        bad += b;
        bad_iters += b != 0;
    }
    result("C1_cpu_write_gpu_read", bad == 0, "iters=%d words_per_iter=1024 bad_words=%llu bad_iters=%llu",
           g_iters, (unsigned long long)bad, (unsigned long long)bad_iters);
}

// C2: GPU write -> CPU read. The CPU reads the destination first so its cache holds old lines.
static void t_gpu_to_cpu(Region* r) {
    const size_t dst = 2 * MIB;
    volatile uint32_t* d = (volatile uint32_t*)(r->cpu + dst);
    uint64_t bad = 0, sink = 0;
    for (int it = 0; it < g_iters; ++it) {
        for (int i = 0; i < 1024; ++i)
            sink += d[i];
        uint32_t seed = 0x1000u + it;
        cmd_begin();
        gpu_fill(r->gpu + dst, 4096, seed, 1);
        cmd_end_host();
        submit_wait();
        for (int i = 0; i < 1024; ++i)
            bad += d[i] != fill_word(seed, i);
    }
    result("C2_gpu_write_cpu_read", bad == 0, "iters=%d bad_words=%llu (sink %llu)", g_iters,
           (unsigned long long)bad, (unsigned long long)(sink & 1));
}

// C3: alternate CPU and GPU updates of the same words, no copies in between.
static void t_roundtrip(Region* r) {
    const size_t off = 3 * MIB;
    volatile uint32_t* c = (volatile uint32_t*)(r->cpu + off);
    for (int i = 0; i < 4; ++i)
        c[i] = 0;
    const int rounds = g_iters / 2;
    for (int it = 0; it < rounds; ++it) {
        cmd_begin();
        struct { uint64_t c; uint32_t n, reps; } pc = {r->gpu + off, 4, 1};
        push(pipe_atomic, &pc, sizeof pc, 1); // 256 invocations, 4 counters: +64 each
        cmd_end_host();
        submit_wait();
        for (int i = 0; i < 4; ++i)
            c[i] = c[i] * 3 + 1;
    }
    // Model the expected values.
    uint32_t e = 0;
    for (int it = 0; it < rounds; ++it)
        e = (e + 64) * 3 + 1;
    int bad = 0;
    for (int i = 0; i < 4; ++i)
        bad += c[i] != e;
    result("C3_cpu_gpu_pingpong_rounds", bad == 0, "rounds=%d expected=%08x got=%08x", rounds, e, c[0]);
}

// C4: GPU atomics then CPU check; CPU atomics then GPU read. Concurrent same-word atomics are
// reported as INFO: Vulkan gives no atomicity guarantee between host and device.
static void t_atomics(Region* r) {
    const size_t off = 4 * MIB, cp = 4 * MIB + 64 * KIB;
    uint32_t* c = (uint32_t*)(r->cpu + off);
    memset(c, 0, 64);
    cmd_begin();
    struct { uint64_t c; uint32_t n, reps; } pc = {r->gpu + off, 16, 16};
    push(pipe_atomic, &pc, sizeof pc, 64);
    cmd_end_host();
    submit_wait();
    int bad = 0;
    for (int i = 0; i < 16; ++i)
        bad += __atomic_load_n(&c[i], __ATOMIC_ACQUIRE) != 64 * 256 * 16 / 16;
    for (int i = 0; i < 16; ++i)
        __atomic_fetch_add(&c[i], 1000u + i, __ATOMIC_SEQ_CST);
    cmd_begin();
    gpu_copy(r->gpu + off, r->gpu + cp, 64, 1);
    cmd_end_host();
    submit_wait();
    uint32_t* g = (uint32_t*)(r->cpu + cp);
    for (int i = 0; i < 16; ++i)
        bad += g[i] != 16384u + 1000u + i;
    result("C4_atomics_synchronized", bad == 0, "gpu_then_cpu_then_gpu bad=%d", bad);

    // Concurrent: GPU adds 64*256*reps over 1 counter while the CPU adds 1 per iteration.
    memset(c, 0, 64);
    const uint32_t reps = 64;
    cmd_begin();
    struct { uint64_t c; uint32_t n, reps; } pc2 = {r->gpu + off, 1, reps};
    push(pipe_atomic, &pc2, sizeof pc2, 64);
    cmd_end_host();
    submit_nowait();
    uint32_t cpu_adds = 0;
    while (vkGetFenceStatus(dev, fence) == VK_NOT_READY && cpu_adds < 50000000u) {
        __atomic_fetch_add(&c[0], 1u, __ATOMIC_SEQ_CST);
        ++cpu_adds;
    }
    wait_fence();
    uint64_t expect = (uint64_t)64 * 256 * reps + cpu_adds;
    result("C4b_atomics_concurrent_same_word", -2, "expected=%llu got=%u lost=%lld cpu_adds=%u (not guaranteed by Vulkan)",
           (unsigned long long)expect, c[0], (long long)expect - c[0], cpu_adds);
}

// C5: one running dispatch exchanges values with the CPU through memory (beyond what Vulkan
// guarantees; tells whether CPU stores reach a running shader and vice versa on this stack).
static double pp_median_us = -1;
static void t_inflight_pingpong(Region* r) {
    const size_t off = 5 * MIB;
    volatile uint32_t* flag = (volatile uint32_t*)(r->cpu + off);
    volatile uint32_t* ack = (volatile uint32_t*)(r->cpu + off + 256);
    volatile uint32_t* st = (volatile uint32_t*)(r->cpu + off + 512);
    *flag = 0;
    *ack = 0;
    st[0] = st[1] = st[2] = 0;
    const uint32_t rounds = 1000;
    cmd_begin();
    struct { uint64_t f, a, s; uint32_t rounds, budget; } pc = {r->gpu + off, r->gpu + off + 256, r->gpu + off + 512,
                                                              rounds, 4000000u};
    push(pipe_pingpong, &pc, sizeof pc, 1);
    cmd_end_host();
    submit_nowait();
    double* lat = calloc(rounds, sizeof(double));
    uint32_t done = 0;
    int timeout = 0;
    for (uint32_t i = 1; i <= rounds; ++i) {
        double t0 = now_us();
        __atomic_store_n(flag, i, __ATOMIC_SEQ_CST);
        while (__atomic_load_n(ack, __ATOMIC_ACQUIRE) != i) {
            if (now_us() - t0 > 2e6) {
                timeout = 1;
                break;
            }
        }
        if (timeout)
            break;
        lat[done++] = now_us() - t0;
    }
    wait_fence();
    if (done) {
        double med = pct(lat, done, 0.5), p99 = pct(lat, done, 0.99);
        pp_median_us = med;
        result("C5_inflight_pingpong", done == rounds ? -2 : 0,
               "rounds=%u/%u gpu_spins=%u gpu_budget_out=%u median_us=%.2f p99_us=%.2f (beyond Vulkan guarantees)",
               done, rounds, st[1], st[2], med, p99);
    } else {
        result("C5_inflight_pingpong", -2, "no round completed, gpu_done=%u spins=%u budget_out=%u", st[0], st[1], st[2]);
    }
    free(lat);
}

// C6: partial writes in one cache line by CPU (bytes) and GPU (words), alternating.
static void t_partial(Region* r) {
    const size_t base = 6 * MIB;
    int bad = 0;
    for (int it = 0; it < 256; ++it) {
        uint8_t* line = r->cpu + base + it * 64;
        memset(line, 0, 64);
        for (int b = 32; b < 64; b += 3)
            line[b] = (uint8_t)(it + b);
        int half = it & 1;
        cmd_begin();
        gpu_fill(r->gpu + base + it * 64 + (half ? 0 : 0), 32, 0x77000000u + it, 1); // words 0..7
        cmd_end_host();
        submit_wait();
        for (int i = 0; i < 8; ++i)
            bad += ((uint32_t*)line)[i] != fill_word(0x77000000u + it, i);
        for (int b = 32; b < 64; ++b)
            bad += line[b] != ((b - 32) % 3 == 0 ? (uint8_t)(it + b) : 0);
        // CPU bytes now land in the GPU-written words while the GPU fills the other half.
        for (int b = 1; b < 32; b += 4)
            line[b] = 0xA5;
        cmd_begin();
        gpu_fill(r->gpu + base + it * 64 + 32, 32, 0x55000000u + it, 1);
        cmd_end_host();
        submit_wait();
        for (int i = 0; i < 8; ++i)
            bad += ((uint32_t*)(line + 32))[i] != fill_word(0x55000000u + it, i);
        for (int b = 1; b < 32; b += 4)
            bad += line[b] != 0xA5;
    }
    result("C6_partial_writes_one_line", bad == 0, "lines=256 bad=%d", bad);
}

static int check_words(volatile uint32_t* p, size_t words, uint32_t seed) {
    int bad = 0;
    for (size_t i = 0; i < words; ++i)
        bad += p[i] != fill_word(seed, (uint32_t)i);
    return bad;
}
static void cpu_fill(void* p, size_t bytes, uint32_t seed) {
    uint32_t* w = p;
    for (size_t i = 0; i < bytes / 4; ++i)
        w[i] = fill_word(seed, (uint32_t)i);
}

// C7: several CPU aliases of the same physical memory, at different offsets and sizes.
static void t_cpu_aliases(Region* r) {
    if (!has_aliases(r)) {
        result("C7_cpu_aliases", -1, "no alias mechanism");
        return;
    }
    const size_t P = 8 * MIB; // physical base of the test window
    uint8_t* va = reserve_va(1 * MIB, 64 * KIB);
    uint8_t *A = va, *B = va + 256 * KIB, *C = va + 512 * KIB;
    double t0 = now_us();
    int e = alias_map(r, P, 256 * KIB, A);
    double t_alias = now_us() - t0;
    e |= alias_map(r, P + 64 * KIB, 128 * KIB, B);
    e |= alias_map(r, P + 16 * KIB, 16 * KIB, C);
    if (e) {
        result("C7_cpu_aliases", 0, "alias_map failed: %s", strerror(errno));
        return;
    }
    vma_flags_info("C7_alias_vmflags", A);
    int bad = 0;
    cpu_fill(r->cpu + P + 80 * KIB, 16 * KIB, 0xA1);     // primary -> A, B
    bad += check_words((uint32_t*)(A + 80 * KIB), 4096, 0xA1);
    bad += check_words((uint32_t*)(B + 16 * KIB), 4096, 0xA1);
    cpu_fill(C, 16 * KIB, 0xC1);                          // C -> primary, A
    bad += check_words((uint32_t*)(r->cpu + P + 16 * KIB), 4096, 0xC1);
    bad += check_words((uint32_t*)(A + 16 * KIB), 4096, 0xC1);
    cmd_begin();                                          // GPU -> A, B
    gpu_fill(r->gpu + P + 64 * KIB, 16 * KIB, 0x6A, 16);
    cmd_end_host();
    submit_wait();
    bad += check_words((uint32_t*)(A + 64 * KIB), 4096, 0x6A);
    bad += check_words((uint32_t*)B, 4096, 0x6A);
    cpu_fill(B + 64 * KIB, 16 * KIB, 0xB2);               // B -> GPU
    cmd_begin();
    gpu_copy(r->gpu + P + 128 * KIB, r->gpu + P + 512 * KIB, 16 * KIB, 16);
    cmd_end_host();
    submit_wait();
    bad += check_words((uint32_t*)(r->cpu + P + 512 * KIB), 4096, 0xB2);
    result("C7_cpu_aliases", bad == 0, "aliases=3 offsets=0/64K/16K bad=%d first_alias_us=%.1f", bad, t_alias);
    munmap(va, 1 * MIB);
}

// C8: two GPU views (two VkBuffers on the same memory at different offsets) in one command buffer.
static void t_gpu_views(Region* r) {
    const size_t voff = 16 * MIB, vsize = 4 * MIB;
    VkBuffer b2 = make_buffer(vsize, r->kind != K_LOCAL);
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(dev, b2, &req);
    if (voff % req.alignment) {
        result("C8_gpu_views", -1, "offset not aligned to %llu", (unsigned long long)req.alignment);
        vkDestroyBuffer(dev, b2, 0);
        return;
    }
    CHECK(vkBindBufferMemory(dev, b2, r->mem, voff));
    uint64_t v2 = buffer_addr(b2);
    const size_t X = 64 * KIB, out = 24 * MIB;
    cmd_begin();
    gpu_fill(r->gpu + voff + X, 16 * KIB, 0x8A, 16);   // write through view 1
    cmd_barrier();
    gpu_copy(v2 + X, r->gpu + out, 16 * KIB, 16);       // read through view 2
    cmd_barrier();
    gpu_fill(v2 + 2 * X, 16 * KIB, 0x8B, 16);           // write through view 2
    cmd_barrier();
    gpu_copy(r->gpu + voff + 2 * X, r->gpu + out + X, 16 * KIB, 16);
    cmd_end_host();
    submit_wait();
    int bad = check_words((uint32_t*)(r->cpu + out), 4096, 0x8A) + check_words((uint32_t*)(r->cpu + out + X), 4096, 0x8B);
    result("C8_gpu_views_same_memory", bad == 0, "view2_offset=%zu MiB bad=%d", voff / MIB, bad);
    vkDestroyBuffer(dev, b2, 0);
}

// C9: 16 KiB granularity: replace one page of an alias, unmap one, remap, reuse the VA.
static void t_remap(Region* r) {
    if (!has_aliases(r)) {
        result("C9_remap_16k", -1, "no alias mechanism");
        return;
    }
    const size_t P = 10 * MIB, Q = 11 * MIB;
    for (int p = 0; p < 4; ++p)
        cpu_fill(r->cpu + P + p * GUEST_PAGE, GUEST_PAGE, 0x100 + p);
    for (int p = 0; p < 4; ++p)
        cpu_fill(r->cpu + Q + p * GUEST_PAGE, GUEST_PAGE, 0x200 + p);
    uint8_t* va = reserve_va(64 * KIB, 64 * KIB);
    int bad = 0, e = alias_map(r, P, 64 * KIB, va);
    double t0 = now_us();
    e |= alias_map(r, Q + 3 * GUEST_PAGE, GUEST_PAGE, va + 2 * GUEST_PAGE); // page 2 -> Q page 3
    double t_replace = now_us() - t0;
    if (e) {
        result("C9_remap_16k", 0, "map failed: %s", strerror(errno));
        return;
    }
    bad += check_words((uint32_t*)va, 4096, 0x100);
    bad += check_words((uint32_t*)(va + GUEST_PAGE), 4096, 0x101);
    bad += check_words((uint32_t*)(va + 2 * GUEST_PAGE), 4096, 0x203);
    bad += check_words((uint32_t*)(va + 3 * GUEST_PAGE), 4096, 0x103);
    // GPU write to Q page 3 is visible through the replaced page.
    cmd_begin();
    gpu_fill(r->gpu + Q + 3 * GUEST_PAGE, GUEST_PAGE, 0x2F3, 16);
    cmd_end_host();
    submit_wait();
    bad += check_words((uint32_t*)(va + 2 * GUEST_PAGE), 4096, 0x2F3);
    // Unmap page 1: access must fault.
    munmap(va + GUEST_PAGE, GUEST_PAGE);
    uint32_t v;
    int fault = try_read((volatile uint32_t*)(va + GUEST_PAGE), &v) != 0;
    // Remap page 1 to Q page 0, then reuse the whole VA for other physical memory.
    e = alias_map(r, Q, GUEST_PAGE, va + GUEST_PAGE);
    bad += e ? 1 : check_words((uint32_t*)(va + GUEST_PAGE), 4096, 0x200);
    munmap(va, 64 * KIB);
    e = alias_map(r, Q, 64 * KIB, va);
    bad += e ? 1 : check_words((uint32_t*)va, 4096, 0x200);
    bad += e ? 1 : check_words((uint32_t*)(va + 3 * GUEST_PAGE), 4096, 0x2F3);
    result("C9_remap_16k", bad == 0 && fault, "bad=%d unmapped_page_faults=%d replace_page_us=%.1f", bad, fault,
           t_replace);
    munmap(va, 64 * KIB);
}

// C10: permission changes on an alias and on the primary view.
static void t_mprotect(Region* r) {
    const size_t P = 12 * MIB;
    uint8_t* va;
    int own = 0;
    if (has_aliases(r)) {
        va = reserve_va(64 * KIB, 64 * KIB);
        if (alias_map(r, P, 64 * KIB, va)) {
            result("C10_mprotect", 0, "alias failed");
            return;
        }
        own = 1;
    } else {
        va = r->cpu + P;
    }
    volatile uint32_t* w = (volatile uint32_t*)va;
    int ok = 1;
    ok &= try_write(w, 1) == 0;
    ok &= mprotect(va, GUEST_PAGE, PROT_READ) == 0;
    int wfault = try_write(w, 2) != 0;
    cmd_begin();
    gpu_fill(r->gpu + P, GUEST_PAGE, 0x10A, 16); // GPU writes while the CPU view is read-only
    cmd_end_host();
    submit_wait();
    int bad = check_words(w, 4096, 0x10A);
    ok &= mprotect(va, GUEST_PAGE, PROT_NONE) == 0;
    uint32_t v;
    int rfault = try_read(w, &v) != 0;
    ok &= mprotect(va, GUEST_PAGE, PROT_READ | PROT_WRITE) == 0;
    ok &= try_write(w + 5, 0xDEADu) == 0;
    cmd_begin();
    gpu_copy(r->gpu + P, r->gpu + P + 32 * KIB, 64, 1);
    cmd_end_host();
    submit_wait();
    bad += ((uint32_t*)(va + 32 * KIB))[5] != 0xDEADu;
    // Same on the primary view (placed map for local).
    int pfault = 0, pok = mprotect(r->cpu + P + 48 * KIB, GUEST_PAGE, PROT_READ) == 0;
    pfault = try_write((volatile uint32_t*)(r->cpu + P + 48 * KIB), 3) != 0;
    pok &= mprotect(r->cpu + P + 48 * KIB, GUEST_PAGE, PROT_READ | PROT_WRITE) == 0;
    result("C10_mprotect", ok && wfault && rfault && pok && pfault && bad == 0,
           "ro_write_faults=%d none_read_faults=%d primary_ro_faults=%d bad=%d alias=%d", wfault, rfault, pfault, bad, own);
    if (own)
        munmap(va, 64 * KIB);
}

// C11: system calls that take buffers in this memory.
static void t_syscalls(Region* r) {
    const size_t P = 14 * MIB;
    uint8_t* va = r->cpu + P;
    uint8_t* alias = 0;
    if (has_aliases(r)) {
        alias = reserve_va(64 * KIB, 64 * KIB);
        if (alias_map(r, P, 64 * KIB, alias))
            alias = 0;
        else
            va = alias;
    }
    char tmp[4096], name[] = "e3v-syscall-XXXXXX";
    for (int i = 0; i < 4096; ++i)
        tmp[i] = (char)(i * 7 + 1);
    int pfd[2];
    int pipe_ok = pipe(pfd) == 0;
    pipe_ok &= write(pfd[1], tmp, 4096) == 4096;
    pipe_ok &= read(pfd[0], va, 4096) == 4096 && !memcmp(va, tmp, 4096);
    memset(tmp, 0, 4096);
    pipe_ok &= write(pfd[1], va, 4096) == 4096;
    pipe_ok &= read(pfd[0], tmp, 4096) == 4096 && !memcmp(va, tmp, 4096);
    close(pfd[0]);
    close(pfd[1]);
    result("C11a_pipe_read_write", pipe_ok, "");

    int fd = mkstemp(name);
    int file_ok = fd >= 0 && pwrite(fd, va, 4096, 0) == 4096;
    memset(va + 4096, 0, 4096);
    file_ok &= pread(fd, va + 4096, 4096, 0) == 4096 && !memcmp(va, va + 4096, 4096);
    result("C11b_file_pread_pwrite", file_ok, "");
    if (fd >= 0) {
        close(fd);
        int dfd = open(name, O_RDONLY | O_DIRECT);
        ssize_t n = dfd >= 0 ? pread(dfd, va + 8192, 4096, 0) : -1;
        int er = errno;
        result("C11c_odirect_read", -2, "ret=%zd errno=%s (needs get_user_pages)", n, n < 0 ? strerror(er) : "0");
        if (dfd >= 0)
            close(dfd);
        unlink(name);
    }

    uint32_t* word = (uint32_t*)(va + 12288);
    *word = 5;
    long fr = syscall(SYS_futex, word, FUTEX_WAIT_PRIVATE, 6, 0, 0, 0);
    int e1 = errno;
    struct timespec to = {0, 1000000};
    long fr2 = syscall(SYS_futex, word, FUTEX_WAIT_PRIVATE, 5, &to, 0, 0);
    int e2 = errno;
    long fw = syscall(SYS_futex, word, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0);
    result("C11d_futex_private", fr == -1 && e1 == EAGAIN && fr2 == -1 && e2 == ETIMEDOUT && fw == 0,
           "wait_mismatch=%s wait_timeout=%s wake=%ld", strerror(e1), strerror(e2), fw);
    errno = 0;
    long sr = syscall(SYS_futex, word, FUTEX_WAIT, 6, 0, 0, 0);
    int e3 = errno;
    long sw = syscall(SYS_futex, word, FUTEX_WAKE, 1, 0, 0, 0);
    int e4 = errno;
    result("C11e_futex_shared", -2, "wait_mismatch=%ld/%s wake=%ld/%s (shared futex keys need the page)", sr,
           strerror(e3), sw, sw < 0 ? strerror(e4) : "ok");

    char buf[256];
    memset(va + 16384, 0x3C, 256);
    struct iovec lv = {buf, 256}, rv = {va + 16384, 256};
    ssize_t pv = process_vm_readv(getpid(), &lv, 1, &rv, 1, 0);
    int e5 = errno;
    result("C11f_process_vm_readv", -2, "ret=%zd %s", pv, pv < 0 ? strerror(e5) : (buf[0] == 0x3C ? "data ok" : "data bad"));
    int mfd = open("/proc/self/mem", O_RDONLY);
    memset(buf, 0, sizeof buf);
    ssize_t pm = mfd >= 0 ? pread(mfd, buf, 256, (off_t)(uintptr_t)(va + 16384)) : -1;
    int e6 = errno;
    result("C11g_proc_self_mem", -2, "ret=%zd %s", pm, pm < 0 ? strerror(e6) : (buf[0] == 0x3C ? "data ok" : "data bad"));
    if (mfd >= 0)
        close(mfd);
    if (alias)
        munmap(alias, 64 * KIB);
}

// C12: the guest unmaps the CPU view while a GPU job that writes the memory is still running;
// the write lands in physical memory and a new view sees it (memory outlives the mapping).
static void t_lifetime(Region* r) {
    if (!has_aliases(r)) {
        result("C12_unmap_during_gpu_write", -1, "no alias mechanism");
        return;
    }
    const size_t P = 15 * MIB;
    uint8_t* va = reserve_va(64 * KIB, 64 * KIB);
    alias_map(r, P, 64 * KIB, va);
    memset(va, 0, 64);
    cmd_begin();
    struct { uint64_t d; uint32_t iters, seed; } pc = {r->gpu + P, 3000000u, 7};
    push(pipe_spin, &pc, sizeof pc, 1);
    cmd_end_host();
    double t0 = now_us();
    submit_nowait();
    munmap(va, 64 * KIB); // guest unmap while in flight
    int pending = vkGetFenceStatus(dev, fence) == VK_NOT_READY;
    wait_fence();
    double t = now_us() - t0;
    uint8_t* va2 = reserve_va(64 * KIB, 64 * KIB);
    int e = alias_map(r, P, 64 * KIB, va2);
    uint32_t* w = (uint32_t*)va2;
    int ok = !e && w[1] == 0xC0FFEEu && w[0] != 0;
    result("C12_unmap_during_gpu_write", ok, "job_was_pending_at_unmap=%d job_ms=%.1f marker=%08x", pending, t / 1e3,
           e ? 0 : w[1]);
    munmap(va2, 64 * KIB);
}

// C13: executable views. Guest direct memory may be mapped with CPU execute permission.
static void t_exec(Region* r) {
    const size_t P = 16 * MIB - GUEST_PAGE;
    uint8_t code[] = {0xB8, 0x2A, 0x00, 0x00, 0x00, 0xC3}; // mov eax, 42; ret
    memcpy(r->cpu + P, code, sizeof code);
    __builtin___clear_cache((char*)r->cpu + P, (char*)r->cpu + P + sizeof code);
    int prim = mprotect(r->cpu + P, GUEST_PAGE, PROT_READ | PROT_EXEC);
    int prim_err = prim ? errno : 0;
    int ran = 0;
    if (prim == 0) {
        int (*fn)(void) = (int (*)(void))(void*)(r->cpu + P);
        ran = fn() == 42;
        mprotect(r->cpu + P, GUEST_PAGE, PROT_READ | PROT_WRITE);
    }
    result("C13a_exec_primary_mprotect", -2, "mprotect=%s ran=%d", prim ? strerror(prim_err) : "ok", ran);
    if (!has_aliases(r))
        return;
    uint8_t* va = reserve_va(GUEST_PAGE, GUEST_PAGE);
    int e = alias_map(r, P, GUEST_PAGE, va);
    int pe = e ? -1 : mprotect(va, GUEST_PAGE, PROT_READ | PROT_WRITE | PROT_EXEC);
    int pe_err = pe ? errno : 0;
    int ran2 = 0;
    if (pe == 0) {
        int (*fn)(void) = (int (*)(void))(void*)va;
        ran2 = fn() == 42;
    }
    result("C13b_exec_alias_mprotect_rwx", -2, "alias=%d mprotect=%s ran=%d", !e, pe ? strerror(pe_err) : "ok", ran2);
    munmap(va, GUEST_PAGE);
}

// C15: the DRM file maps a BO only from its start (drm_gem_mmap exact lookup); another DRM
// file of the same GPU may not map it at all (drm_vma_node_is_allowed).
static void t_drm_offset(Region* r) {
    if (r->kind != K_LOCAL || r->drm_fd < 0) {
        result("C15_drm_mmap_rules", -1, "local backend only");
        return;
    }
    void* a = mmap(0, 4096, PROT_READ, MAP_SHARED, r->drm_fd, r->drm_off);
    int ea = a == MAP_FAILED ? errno : 0;
    void* b = mmap(0, 4096, PROT_READ, MAP_SHARED, r->drm_fd, r->drm_off + 65536);
    int eb = b == MAP_FAILED ? errno : 0;
    int other = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    void* c = other >= 0 ? mmap(0, 4096, PROT_READ, MAP_SHARED, other, r->drm_off) : MAP_FAILED;
    int ec = c == MAP_FAILED ? errno : 0;
    result("C15_drm_mmap_rules", a != MAP_FAILED && b == MAP_FAILED && c == MAP_FAILED,
           "start=%s inner_offset=%s other_drm_file=%s", ea ? strerror(ea) : "ok", eb ? strerror(eb) : "ok",
           ec ? strerror(ec) : "ok");
    if (a != MAP_FAILED)
        munmap(a, 4096);
    if (b != MAP_FAILED)
        munmap(b, 4096);
    if (c != MAP_FAILED)
        munmap(c, 4096);
    if (other >= 0)
        close(other);
}

// C14: when does the memory of a new region count against RAM (MemAvailable) and GTT?
static void t_commit(void) {
    const size_t sz = 256 * MIB;
    uint64_t a0 = meminfo_kib("MemAvailable"), g0 = gtt_used();
    Region r;
    if (region_create(&r, g_kind, g_mem, g_kind == K_UDMABUF ? 64 * MIB : sz, 1)) {
        result("C14_commit_accounting", -1, "create failed");
        return;
    }
    size_t s = r.size;
    uint64_t a1 = meminfo_kib("MemAvailable"), g1 = gtt_used();
    memset(r.cpu, 1, s);
    uint64_t a2 = meminfo_kib("MemAvailable"), g2 = gtt_used();
    cmd_begin();
    gpu_fill(r.gpu, 4096, 1, 1);
    cmd_end_host();
    submit_wait();
    uint64_t a3 = meminfo_kib("MemAvailable"), g3 = gtt_used();
    region_destroy(&r);
    uint64_t a4 = meminfo_kib("MemAvailable"), g4 = gtt_used();
    result("C14_commit_accounting", -2,
           "size_mib=%zu avail_drop_mib create=%.0f touch=%.0f gpu=%.0f after_free=%.0f gtt_mib create=%.0f touch=%.0f gpu=%.0f after_free=%.0f",
           s / MIB, ((double)a0 - a1) / 1024, ((double)a0 - a2) / 1024, ((double)a0 - a3) / 1024, ((double)a0 - a4) / 1024,
           ((double)g1 - g0) / MIB, ((double)g2 - g0) / MIB, ((double)g3 - g0) / MIB, ((double)g4 - g0) / MIB);
}

static void run_correct(void) {
    Region r;
    size_t size = g_region_mib * MIB;
    if (size < 32 * MIB)
        size = 32 * MIB;
    uint64_t g0 = gtt_used();
    double t0 = now_us();
    if (region_create(&r, g_kind, g_mem, size, 1)) {
        result("C0_create", 0, "region_create failed");
        return;
    }
    double tc = now_us() - t0;
    memset(r.cpu, 0, size);
    result("C0_create", 1, "size_mib=%llu type=%u flags=0x%x gpu=%#llx create_us=%.0f gtt_delta_mib=%.1f alias=%s",
           (unsigned long long)(size / MIB), r.type, memprops.memoryTypes[r.type].propertyFlags, (unsigned long long)r.gpu, tc,
           ((double)gtt_used() - g0) / MIB, has_aliases(&r) ? "yes" : "no");
    vma_flags_info("C0_primary_vmflags", r.cpu);
    t_cpu_to_gpu(&r);
    t_gpu_to_cpu(&r);
    t_roundtrip(&r);
    t_atomics(&r);
    t_inflight_pingpong(&r);
    t_partial(&r);
    t_cpu_aliases(&r);
    t_gpu_views(&r);
    t_remap(&r);
    t_mprotect(&r);
    t_syscalls(&r);
    t_lifetime(&r);
    t_exec(&r);
    t_drm_offset(&r);
    region_destroy(&r);
    t_commit();
}

// ------------------------------------------------------------------------------------------
// Performance

static double gpu_time_ms(void (*rec)(void*), void* arg) {
    cmd_begin();
    vkCmdResetQueryPool(cmd, qpool, 0, 2);
    vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qpool, 0);
    rec(arg);
    vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qpool, 1);
    cmd_end_host();
    submit_wait();
    uint64_t ts[2];
    CHECK(vkGetQueryPoolResults(dev, qpool, 0, 2, sizeof ts, ts, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
    return (ts[1] - ts[0]) * ts_period_ns / 1e6;
}
typedef struct { uint64_t a, b, bytes; } BwArg;
static void rec_copy(void* p) { BwArg* a = p; gpu_copy(a->a, a->b, a->bytes, 1024); }
static void rec_fill(void* p) { BwArg* a = p; gpu_fill(a->a, a->bytes, 0x1234, 1024); }
static void rec_reduce(void* p) {
    BwArg* a = p;
    struct { uint64_t s, o; uint32_t n, pad; } pc = {a->a, a->b, (uint32_t)(a->bytes / 16), 0};
    push(pipe_reduce, &pc, sizeof pc, 1024);
}

static uint64_t cpu_sum(const uint64_t* p, size_t n) {
    uint64_t a = 0, b = 0, c = 0, d = 0;
    for (size_t i = 0; i + 4 <= n; i += 4) {
        a += p[i];
        b += p[i + 1];
        c += p[i + 2];
        d += p[i + 3];
    }
    return a + b + c + d;
}

static void run_perf(void) {
    // P1: creation, first touch, second touch, destroy, GTT/RSS deltas across sizes.
    const size_t sizes[] = {16, 64, 256, 512, 1024};
    for (int si = 0; si < 5; ++si) {
        size_t mib = sizes[si];
        uint64_t avail = meminfo_kib("MemAvailable") / 1024;
        if (mib + 1024 > avail) {
            perf("alloc_skipped", (double)mib, "MiB", "mem_available_mib=%llu", (unsigned long long)avail);
            continue;
        }
        for (int rep = 0; rep < 3; ++rep) {
            Region r;
            uint64_t g0 = gtt_used(), v0 = vram_used(), rss0 = self_kib("VmRSS");
            double t0 = now_us();
            if (region_create(&r, g_kind, g_mem, mib * MIB, 1)) {
                perf("alloc_failed", (double)mib, "MiB", 0);
                break;
            }
            double t1 = now_us();
            memset(r.cpu, 0x5A, mib * MIB);
            double t2 = now_us();
            memset(r.cpu, 0xA5, mib * MIB);
            double t3 = now_us();
            // First GPU use (makes imports resident / charges GTT).
            cmd_begin();
            gpu_fill(r.gpu, 4096, 1, 1);
            cmd_end_host();
            double t4 = now_us();
            submit_wait();
            double t5 = now_us();
            uint64_t g1 = gtt_used(), v1 = vram_used(), rss1 = self_kib("VmRSS");
            region_destroy(&r);
            double t6 = now_us();
            perf("create_map_us", t1 - t0, "us", "size_mib=%zu rep=%d", mib, rep);
            perf("first_touch_gbps", mib / 1024.0 / ((t2 - t1) / 1e6), "GiB/s", "size_mib=%zu rep=%d", mib, rep);
            perf("second_touch_gbps", mib / 1024.0 / ((t3 - t2) / 1e6), "GiB/s", "size_mib=%zu rep=%d", mib, rep);
            perf("first_gpu_submit_us", t5 - t4, "us", "size_mib=%zu rep=%d", mib, rep);
            perf("destroy_us", t6 - t5, "us", "size_mib=%zu rep=%d", mib, rep);
            perf("gtt_delta_mib", ((double)g1 - g0) / MIB, "MiB", "size_mib=%zu rep=%d", mib, rep);
            perf("vram_delta_mib", ((double)v1 - v0) / MIB, "MiB", "size_mib=%zu rep=%d", mib, rep);
            perf("rss_delta_mib", ((double)rss1 - rss0) / 1024, "MiB", "size_mib=%zu rep=%d", mib, rep);
        }
    }

    // Working region for bandwidth/latency.
    size_t size = g_region_mib * MIB;
    Region r;
    if (region_create(&r, g_kind, g_mem, size, 1)) {
        perf("region_failed", (double)g_region_mib, "MiB", 0);
        return;
    }
    memset(r.cpu, 1, size);
    // Alias cost.
    if (has_aliases(&r)) {
        uint8_t* va = reserve_va(64 * MIB, 64 * KIB);
        double t[64];
        for (int i = 0; i < 64; ++i) {
            double t0 = now_us();
            alias_map(&r, (size_t)i * GUEST_PAGE, GUEST_PAGE, va + (size_t)i * GUEST_PAGE);
            t[i] = now_us() - t0;
        }
        perf("alias_map_16k_us", pct(t, 64, 0.5), "us", "p90=%.2f", pct(t, 64, 0.9));
        for (int i = 0; i < 16; ++i) {
            double t0 = now_us();
            alias_map(&r, (size_t)i * 4 * MIB, 4 * MIB, va + 4 * MIB * (size_t)i);
            t[i] = now_us() - t0;
        }
        perf("alias_map_4m_us", pct(t, 16, 0.5), "us", 0);
        double ta = now_us();
        volatile uint8_t sink = 0;
        for (size_t o = 0; o < 64 * MIB; o += 4096)
            sink += va[o];
        perf("alias_first_access_per_page_us", (now_us() - ta) / (64 * MIB / 4096), "us", 0);
        (void)sink;
        munmap(va, 64 * MIB);
    }
    // P2: CPU bandwidth.
    size_t bw = size / 2;
    int slow_read = g_mem != M_CACHED && g_kind != K_UDMABUF;
    size_t rd = slow_read ? (bw < 16 * MIB ? bw : 16 * MIB) : bw;
    double v[7];
    volatile uint64_t sink = 0;
    for (int i = 0; i < 7; ++i) {
        double t0 = now_us();
        sink += cpu_sum((uint64_t*)r.cpu, rd / 8);
        v[i] = rd / 1073741824.0 / ((now_us() - t0) / 1e6);
    }
    perf("cpu_read_gbps", pct(v, 7, 0.5), "GiB/s", "bytes_mib=%zu min=%.3f max=%.3f", rd / MIB, v[0], v[6]);
    for (int i = 0; i < 7; ++i) {
        double t0 = now_us();
        memset(r.cpu, i, bw);
        v[i] = bw / 1073741824.0 / ((now_us() - t0) / 1e6);
    }
    perf("cpu_write_gbps", pct(v, 7, 0.5), "GiB/s", "bytes_mib=%zu", bw / MIB);
    for (int i = 0; i < 7; ++i) {
        double t0 = now_us();
        memcpy(r.cpu + bw, r.cpu, rd);
        v[i] = rd / 1073741824.0 / ((now_us() - t0) / 1e6);
    }
    perf("cpu_copy_gbps", pct(v, 7, 0.5), "GiB/s", "bytes_mib=%zu", rd / MIB);
    // P3: CPU load latency, random pointer chase over 64 MiB (16 MiB for uncached kinds).
    {
        size_t span = slow_read ? 16 * MIB : 64 * MIB;
        size_t n = span / 64;
        uint64_t* p = (uint64_t*)r.cpu;
        uint32_t* perm = malloc(n * sizeof(uint32_t));
        for (size_t i = 0; i < n; ++i)
            perm[i] = (uint32_t)i;
        srand(42);
        for (size_t i = n - 1; i > 0; --i) {
            size_t j = (size_t)rand() % (i + 1);
            uint32_t t = perm[i];
            perm[i] = perm[j];
            perm[j] = t;
        }
        for (size_t i = 0; i < n; ++i)
            p[(size_t)perm[i] * 8] = (uint64_t)perm[(i + 1) % n] * 8;
        free(perm);
        size_t steps = slow_read ? 200000 : 2000000;
        uint64_t idx = 0;
        double t0 = now_us();
        for (size_t s = 0; s < steps; ++s)
            idx = p[idx];
        double ns = (now_us() - t0) * 1e3 / steps;
        sink += idx;
        perf("cpu_load_latency_ns", ns, "ns", "span_mib=%zu", span / MIB);
    }
    (void)sink;
    // P4: GPU bandwidth (copy counts read + write bytes).
    BwArg a = {r.gpu, r.gpu + bw, bw};
    gpu_time_ms(rec_copy, &a);
    for (int i = 0; i < 7; ++i)
        v[i] = 2.0 * bw / 1073741824.0 / (gpu_time_ms(rec_copy, &a) / 1e3);
    perf("gpu_copy_gbps", pct(v, 7, 0.5), "GiB/s", "bytes_mib=%zu (read+write)", bw / MIB);
    a.bytes = size;
    for (int i = 0; i < 7; ++i)
        v[i] = size / 1073741824.0 / (gpu_time_ms(rec_fill, &a) / 1e3);
    perf("gpu_write_gbps", pct(v, 7, 0.5), "GiB/s", "bytes_mib=%zu", size / MIB);
    a.a = r.gpu;
    a.b = r.gpu + size - 1 * MIB;
    a.bytes = size - 2 * MIB;
    for (int i = 0; i < 7; ++i)
        v[i] = a.bytes / 1073741824.0 / (gpu_time_ms(rec_reduce, &a) / 1e3);
    perf("gpu_read_gbps", pct(v, 7, 0.5), "GiB/s", "bytes_mib=%zu", (size_t)(a.bytes / MIB));
    // P5: submit + completion latency of a tiny dispatch, read back by the CPU.
    {
        int n = g_iters;
        double* ts = malloc(n * sizeof(double));
        double* te = malloc(n * sizeof(double));
        volatile uint32_t* w = (volatile uint32_t*)r.cpu;
        int bad = 0;
        for (int i = 0; i < n; ++i) {
            cmd_begin();
            gpu_fill(r.gpu, 4, (uint32_t)i, 1);
            cmd_end_host();
            double t0 = now_us();
            submit_nowait();
            double t1 = now_us();
            wait_fence();
            bad += w[0] != fill_word((uint32_t)i, 0);
            te[i] = now_us() - t0;
            ts[i] = t1 - t0;
        }
        perf("submit_call_us", pct(ts, n, 0.5), "us", "p90=%.2f p99=%.2f", pct(ts, n, 0.9), pct(ts, n, 0.99));
        perf("submit_roundtrip_us", pct(te, n, 0.5), "us", "p90=%.2f p99=%.2f bad=%d", pct(te, n, 0.9), pct(te, n, 0.99), bad);
        free(ts);
        free(te);
    }
    // P6: in-dispatch CPU<->GPU ping-pong latency.
    t_inflight_pingpong(&r);
    region_destroy(&r);
}

// ------------------------------------------------------------------------------------------
// Submission overhead versus the number of allocations of this backend.

static void run_submit(void) {
    Region main_r;
    if (region_create(&main_r, g_kind, g_mem, 16 * MIB, 1)) {
        perf("submit_setup_failed", 0, "", 0);
        return;
    }
    Region* extra = calloc(g_bos ? g_bos : 1, sizeof(Region));
    double* ta = malloc((g_bos ? g_bos : 1) * sizeof(double));
    uint64_t g0 = gtt_used();
    int made = 0;
    for (int i = 0; i < g_bos; ++i) {
        double t0 = now_us();
        if (region_create(&extra[i], g_kind, g_mem, g_bo_kib * KIB, 0))
            break;
        ta[i] = now_us() - t0;
        ++made;
    }
    if (made)
        perf("extra_alloc_us", pct(ta, made, 0.5), "us", "bos=%d bo_kib=%zu p90=%.1f", made, g_bo_kib, pct(ta, made, 0.9));
    int n = g_iters;
    double* ts = malloc(n * sizeof(double));
    double* te = malloc(n * sizeof(double));
    double* tg = malloc(n * sizeof(double));
    for (int i = 0; i < n + 50; ++i) {
        cmd_begin();
        vkCmdResetQueryPool(cmd, qpool, 0, 2);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qpool, 0);
        gpu_fill(main_r.gpu, 4, (uint32_t)i, 1);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qpool, 1);
        cmd_end_host();
        double t0 = now_us();
        submit_nowait();
        double t1 = now_us();
        wait_fence();
        double t2 = now_us();
        uint64_t q[2];
        CHECK(vkGetQueryPoolResults(dev, qpool, 0, 2, sizeof q, q, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
        if (i >= 50) {
            ts[i - 50] = t1 - t0;
            te[i - 50] = t2 - t0;
            tg[i - 50] = (q[1] - q[0]) * ts_period_ns / 1e3;
        }
    }
    uint64_t g1 = gtt_used();
    perf("submit_call_us", pct(ts, n, 0.5), "us", "bos=%d bo_kib=%zu p90=%.2f p99=%.2f", made, g_bo_kib, pct(ts, n, 0.9),
         pct(ts, n, 0.99));
    perf("submit_roundtrip_us", pct(te, n, 0.5), "us", "bos=%d bo_kib=%zu p90=%.2f p99=%.2f", made, g_bo_kib,
         pct(te, n, 0.9), pct(te, n, 0.99));
    perf("gpu_exec_us", pct(tg, n, 0.5), "us", "bos=%d bo_kib=%zu", made, g_bo_kib);
    perf("extra_gtt_mib", ((double)g1 - g0) / MIB, "MiB", "bos=%d bo_kib=%zu", made, g_bo_kib);
    for (int i = 0; i < made; ++i)
        region_destroy(&extra[i]);
    region_destroy(&main_r);
    free(extra);
    free(ta);
    free(ts);
    free(te);
    free(tg);
}
