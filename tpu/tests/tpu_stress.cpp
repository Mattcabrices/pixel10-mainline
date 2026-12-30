// Stress test for the TPU: rising sizes, every answer checked, stops on the first problem.
#include "freetpu.h"
#include "freetpu_internal.h"
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>
using Clock = std::chrono::steady_clock;
static double since(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }
static uint32_t rng = 1;
static uint32_t rnd() { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }
static int hottest() {
  int m = 0;
  for (int i = 0; i < 64; ++i) {
    char p[80]; std::snprintf(p, sizeof p, "/sys/class/thermal/thermal_zone%d/temp", i);
    FILE* f = std::fopen(p, "r"); if (!f) continue;
    int v = 0; if (std::fscanf(f, "%d", &v) == 1 && v > m) m = v;
    std::fclose(f);
  }
  return m;
}
static long avail_kb() {
  FILE* f = std::fopen("/proc/meminfo", "r"); char l[128]; long v = 0;
  while (f && std::fgets(l, sizeof l, f)) if (std::sscanf(l, "MemAvailable: %ld", &v) == 1) break;
  if (f) std::fclose(f);
  return v;
}
struct Shape { uint32_t m, k, n; bool dense; double secs; };

int main(int argc, char** argv) {
  const char* dive = nullptr; bool mock = false; int inject = -1; double scale = 1.0;
  for (int i = 1; i < argc; ++i) {
    if (!std::strcmp(argv[i], "--mock")) mock = true;
    else if (!std::strcmp(argv[i], "--dive-interp") && i + 1 < argc) dive = argv[++i];
    else if (!std::strcmp(argv[i], "--inject") && i + 1 < argc) inject = std::atoi(argv[++i]);
    else if (!std::strcmp(argv[i], "--scale") && i + 1 < argc) scale = std::atof(argv[++i]);
    else return 2;
  }
  setvbuf(stdout, nullptr, _IOLBF, 0);
  freetpu_config_t cfg = freetpu_config_default();
  cfg.mock_mode = mock; cfg.max_inflight = 16;
  freetpu_context_t* ctx = nullptr;
  if (freetpu_context_create(&cfg, &ctx) != FREETPU_OK) { std::puts("FAIL: context"); return 1; }
  if (freetpu_gemm_register_builtin_emitter(ctx, dive) != FREETPU_OK) {
    std::printf("FAIL: emitter %s\n", freetpu_context_last_error(ctx)); freetpu_context_destroy(ctx); return 1;
  }
  const Shape shapes[] = {
    {1, 64, 64, false, 4}, {1, 512, 512, false, 5}, {1, 1536, 1536, false, 7}, {1, 2048, 2048, false, 7},
    {64, 512, 512, false, 6}, {64, 1536, 1536, false, 10}, {1, 1536, 1536, true, 6}, {64, 1536, 1536, true, 8}};
  const int V = 4;
  bool ok = true; uint64_t calls_all = 0, ans_all = 0; int peak = hottest();
  std::printf("start temp=%d avail_kb=%ld mock=%d\n", peak, avail_kb(), freetpu_context_is_mock(ctx));
  for (const Shape& s : shapes) {
    const size_t cnt = size_t(s.m) * s.n;
    std::vector<int8_t> b(size_t(s.n) * s.k, 0), a[V];
    if (s.dense) for (auto& x : b) x = int8_t(int(rnd() % 255) - 127);
    else for (uint32_t n = 0; n < s.n; ++n) for (uint32_t g = 0; g < s.k / 8; ++g) {
      b[size_t(n) * s.k + g * 8 + ((n * 5 + g * 3 + (n >> 3) * g) & 7)] = 1;
      b[size_t(n) * s.k + g * 8 + ((n * 5 + g * 3 + (n >> 3) * g + 4) & 7)] = -1;
    }
    const int32_t D = int32_t(ob::compute_tile_scale_D(b.data(), s.n, s.k, s.k, 0));
    std::vector<int32_t> want[V], out(cnt);
    uint64_t clipped = 0;
    for (int v = 0; v < V; ++v) {
      a[v].resize(size_t(s.m) * s.k); want[v].resize(cnt);
      for (auto& x : a[v]) x = s.dense ? int8_t(int(rnd() % 129) - 64) : int8_t((int(rnd() % 3) - 1) * D);
      for (uint32_t m = 0; m < s.m; ++m) for (uint32_t n = 0; n < s.n; ++n) {
        const int8_t *ar = &a[v][size_t(m) * s.k], *br = &b[size_t(n) * s.k]; int32_t acc = 0;
        for (uint32_t k = 0; k < s.k; ++k) acc += int32_t(ar[k]) * br[k];
        double q = std::nearbyint(double(acc) / D);
        if (q > 127 || q < -128) { ++clipped; q = q > 0 ? 127 : -128; }
        want[v][size_t(m) * s.n + n] = (s.dense && !mock) ? int32_t(q) * D : acc;
      }
    }
    if (!s.dense && (clipped || D > 127)) { std::printf("FAIL: test data not exact D=%d clipped=%llu\n", D, (unsigned long long)clipped); ok = false; break; }
    uint64_t calls = 0, hw = 0, tiles = 0, off1 = 0, bad = 0, wall = 0; uint64_t hwmin = ~0ull, hwmax = 0; int hot = 0;
    auto t0 = Clock::now(); std::string why;
    while (since(t0) < s.secs * scale || calls < V) {
      hot = std::max(hot, hottest());
      if (hot >= 60000) { why = "temperature"; break; }
      if (access("/tmp/t/stop", F_OK) == 0) { why = "stop file"; break; }
      const int v = int(calls % V); freetpu_invoke_stats_t st{};
      std::fill(out.begin(), out.end(), 0x5a5a5a5a);
      const freetpu_status_t rc = freetpu_gemm_matmul_int8(ctx, a[v].data(), b.data(), nullptr, out.data(), s.m, s.k, s.n, 0, 0, &st);
      if (rc != FREETPU_OK) { why = std::string("call failed: ") + freetpu_status_string(rc) + " " + freetpu_context_last_error(ctx); break; }
      if (!mock && ((st.flags & (FREETPU_STAT_FLAG_MOCK | FREETPU_STAT_FLAG_CPU_FALLBACK)) || !(st.flags & FREETPU_STAT_FLAG_EMITTER_USED) || !st.hw_execution_us)) { why = "not done by the TPU"; break; }
      if (inject >= 0 && calls_all == uint64_t(inject)) out[cnt / 2] += 3 * D;
      for (size_t i = 0; i < cnt; ++i) {
        const int64_t d = std::llabs(int64_t(out[i]) - want[v][i]);
        if (!d) continue;
        if (s.dense && d <= D) { ++off1; continue; }
        if (!bad++) std::printf("WRONG call=%llu index=%zu tpu=%d want=%d D=%d\n", (unsigned long long)calls, i, out[i], want[v][i], D);
      }
      ++calls; ++calls_all; ans_all += cnt; hw += st.hw_execution_us; wall += st.wall_time_us; tiles += st.tiles_dispatched;
      hwmin = std::min<uint64_t>(hwmin, st.hw_execution_us); hwmax = std::max<uint64_t>(hwmax, st.hw_execution_us);
      if (bad) { why = "wrong answers"; break; }
    }
    peak = std::max(peak, hot);
    const double c = calls ? double(calls) : 1;
    std::printf("%s %ux%ux%u calls=%llu tiles=%.0f answers=%llu wrong=%llu off_by_one_step=%llu clipped_want=%llu D=%d hw_us avg=%.0f min=%llu max=%llu call_us=%.0f GMAC/s hw=%.0f call=%.0f temp=%d%s%s\n",
      s.dense ? "dense" : "exact", s.m, s.k, s.n, (unsigned long long)calls, tiles / c, (unsigned long long)(calls * cnt), (unsigned long long)bad,
      (unsigned long long)off1, (unsigned long long)clipped, D, hw / c, (unsigned long long)(calls ? hwmin : 0), (unsigned long long)hwmax, wall / c,
      hw ? double(cnt) * s.k * calls / hw / 1000 : 0, wall ? double(cnt) * s.k * calls / wall / 1000 : 0, hot, why.empty() ? "" : " STOPPED: ", why.c_str());
    if (!why.empty()) { ok = false; break; }
  }
  std::printf("total calls=%llu answers=%llu peak_temp=%d avail_kb=%ld\n%s\n", (unsigned long long)calls_all, (unsigned long long)ans_all, peak, avail_kb(), ok ? "STRESS PASS" : "STRESS FAIL");
  freetpu_context_destroy(ctx);
  return ok ? 0 : 1;
}
