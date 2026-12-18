// The cost of a draw on the processor, for a profile (perf) on the host: skipped unless HM_BENCH is set.
//   HM_BENCH=1 out/host-mesa/tests bench_
// A command buffer like the window server's (CoreAnimation's) on the phone: 15 passes into an 828 x 1792 target, about
// 100 draws in all, one program; HM_BENCH_N buffers of them (default 200). Says the time per draw.
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "test.hpp"

#include "hakios-metal/hakios_metal.h"

namespace {
std::vector<uint8_t> benchFile(const char* path) {
    std::vector<uint8_t> out;
    if (FILE* f = fopen(path, "rb")) {
        uint8_t buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.insert(out.end(), buf, buf + n);
        fclose(f);
    }
    return out;
}
}  // namespace

TEST(bench_draws_through_c) {
    if (getenv("HM_BENCH") == nullptr || !hakios_metal_has_compiler()) return;
    const int buffers = getenv("HM_BENCH_N") != nullptr ? atoi(getenv("HM_BENCH_N")) : 200;
    hakios_metal_device* d = hakios_metal_open_fake();
    hakios_metal_texture* rt = hakios_metal_texture_new(d, 2, 70, 828, 1792, HAKIOS_METAL_TEXTURE_USAGE_RENDER_TARGET | 1);
    std::vector<uint8_t> vsBc = benchFile("out/host/kernels/tri_flat_vs.bc"), fsBc = benchFile("out/host/kernels/tri_flat_fs.bc");
    hakios_metal_program* p = hakios_metal_program_new_bitcode(vsBc.data(), vsBc.size(), fsBc.data(), fsBc.size(), 70);
    CHECK(rt != nullptr && p != nullptr);
    if (rt == nullptr || p == nullptr) return;
    hakios_metal_queue* q = hakios_metal_queue_new(d);
    struct hakios_metal_render_pass pass = {rt, 1, 1, {0, 0, 0, 0}, {0, 0, 0, 0}, nullptr, 0, 0, 1.0, 0, 7, 0, {}, 0, nullptr, 0, 0, 0, 0, {}, {}, 0, 0, nullptr, 0, 0, 0, 0, 0, 0, 0, 0, {}, {}, 0};
    double encoding = 0;
    long draws = 0;
    for (int b = 0; b < buffers; b++) {
        hakios_metal_cb* cb = hakios_metal_cb_new(q);
        const auto began = std::chrono::steady_clock::now();
        for (int pi = 0; pi < 15; pi++) {
            struct hakios_metal_scissor sc = {0, unsigned(pi * 100), 828, 100};
            for (int i = 0; i < 7; i++, draws++) {
                hakios_metal_cb_draw(cb, p, &pass, nullptr, &sc, 3, 0, 3, 1, nullptr, nullptr, 0, nullptr, nullptr, 0);
            }
        }
        encoding += std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
        hakios_metal_cb_commit(cb, nullptr, nullptr);
        hakios_metal_cb_wait(cb);
        hakios_metal_cb_free(cb);
    }
    std::printf("       %ld draws, %.1f us of encoding each\n", draws, encoding * 1e6 / double(draws));
    hakios_metal_program_free(p);
    hakios_metal_texture_free(rt);
    hakios_metal_queue_free(q);
    hakios_metal_close(d);
}
