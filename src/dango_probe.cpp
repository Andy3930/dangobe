// DangoProbe v0.4.0 — 相机探针
// 1) 注册 HUD 模块（已验证）
// 2) hook LevelRendererCamera 构造函数（66.1: base+0xb7bc5f0），拿到实例
// 3) 把实例内存快照写入 data/inst_N.bin，供离线找视图/投影矩阵
#include <android/log.h>
#include <jni.h>
#include <dlfcn.h>
#include <link.h>
#include <elf.h>
#include <atomic>
#include <dirent.h>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <functional>
#include <new>
#include <zlib.h>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>
#include <sys/stat.h>
#include <vector>
#include <map>
#include <csetjmp>
#include <csignal>
#include <unistd.h>
#include <sys/system_properties.h>
static const char *kDangoVer = "7.62";   // 统一版本号（横幅/关于页共用）
#include <errno.h>

#define TAG "DangoProbe"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)

namespace pl::modmenu {
struct HudSurfaceSize { float width, height; };
struct DrawCommand {
  int type; float x, y, w, h, x3, y3; uint32_t color; float size; char pad[4];
  unsigned char text[24], fontId[24], imageId[24];
};
static_assert(sizeof(DrawCommand) == 112);
struct ModuleInfo { unsigned char raw[272]; };
static_assert(sizeof(ModuleInfo) == 272);
struct ButtonInfo {
  unsigned char buttonId[24];
  unsigned char moduleId[24];
  unsigned char displayName[24];
  unsigned char modId[24];
  unsigned char label[24];
  int32_t androidKeyCode;
  int32_t behavior;
  uint8_t defaultVisible;
  uint8_t pad0[3];
  int32_t stylePreset;
  uint32_t normalBgColor;
  uint32_t activeBgColor;
  uint32_t borderColor;
  uint32_t textColor;
  uint32_t activeTextColor;
  float widthScale;
  float heightScale;
  int32_t iconFormat;
  uint8_t hideLabelWhenIconPresent;
  uint8_t pad1[7];
  unsigned char iconData[24];
  unsigned char activeIconData[24];
  std::function<void(std::string_view, int, float)> onEvent;
};
static_assert(sizeof(ButtonInfo) == 272, "ButtonInfo must be 272 bytes");
bool registerButton(const ButtonInfo &info);
void unregisterButton(std::string_view id);

bool registerFont(std::string_view fontId, std::span<const unsigned char> ttfData);
bool registerModule(const ModuleInfo &info);
bool setModuleEnabled(std::string_view moduleId, bool enabled);
void submitDrawCommands(std::string_view id, std::span<const DrawCommand> cmds);
HudSurfaceSize getHudSurfaceSize();
}  // namespace pl::modmenu

namespace pl::input {
struct TouchEvent { int action; int pointerId; float x; float y; };
void registerTouchCallback(std::function<bool(const TouchEvent &)> cb);
}  // namespace pl::input

namespace pl::memory {
enum HookPriority : int { Highest = 0, High = 100, Normal = 200, Low = 300, Lowest = 400 };
int hook(void *target, void *detour, void **original, HookPriority priority = Normal);
}  // namespace pl::memory

namespace {

bool kugou_try_krc(const std::string &title, const std::string &artist);
static bool qq_qrc_fetch_lyric(const std::string &mid, long long songid, const std::string &title,
                               const std::string &artist, const std::string &album, int dur_s, int session = -1);
static bool qq_credit_line(const std::string &ln);
static std::string b64_decode(const std::string &in);

std::string g_log_path, g_data_dir, g_module_id;
static std::string title_cache_get(const std::string &base);
static void identify_unknown_tracks_bg();
bool g_explicit_data = false;
std::atomic<bool> g_early_registered{false};
std::atomic<bool> g_running{false};
std::thread g_draw_thread;
std::atomic<uintptr_t> g_lib_base{0};
std::atomic<uintptr_t> g_inst{0};
constexpr uintptr_t kTbiMask = 0x00FFFFFFFFFFFFFFULL;
static uintptr_t untag(uintptr_t p) { return p & kTbiMask; }
std::atomic<int> g_ctor_calls{0};
std::atomic<int> g_snaps{0};

// 多版本地址表（由离线 RTTI/vtable/形状匹配分析得出）
struct VerAddrs {
  uintptr_t ctor;      // LevelRendererCamera 构造函数
  uintptr_t res;       // HybridResourceHandler::onResourceRequest
  uintptr_t push;      // Router::_pushRoute
  uintptr_t vt_listener;  // LevelRendererCameraListeners vtable（实际构造的类）
  uintptr_t touch;     // onTouchEventNative（JNI 触摸桥）
};
static VerAddrs g_addrs{};
static std::atomic<int> g_auto_cam{0};        // 1=运行时自动探测相机（未知版本）
static std::atomic<uintptr_t> g_auto_proj{0};  // 已探测到的 proj 地址

static VerAddrs pick_addrs(const char *bid) {
  if (std::strcmp(bid, "e96ddd68541814923c35460f8b99f27a66c51232") == 0) {
    return {0xb7bc5f0, 0x9f841e0, 0x9f9164c, 0x13a56098, 0};  // 1.26.66.1
  }
  if (std::strcmp(bid, "c60fa32908019eecae39ebfe7bac5755dc35cde2") == 0) {
    return {0xb7bc210, 0x9f84100, 0x9f9156c, 0x13a557b0, 0x82e80f0};  // 1.26.62.1
  }
  return {};
}

void flog(const char *fmt, ...) {
  static std::atomic<int> writes{0};
  static std::atomic<bool> rotated{false};
  if (++writes % 400 == 0 && !rotated.exchange(true)) {
    const std::string p = g_data_dir + "/probe.log";
    if (FILE *f = fopen(p.c_str(), "rb")) {
      fseek(f, 0, SEEK_END);
      const long sz = ftell(f);
      fclose(f);
      if (sz > 4 * 1024 * 1024) std::remove(p.c_str());
    }
    rotated.store(false);
  }
  char buf[1024];
  va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
  LOGI("%s", buf);
  if (g_log_path.empty()) return;
  FILE *f = fopen(g_log_path.c_str(), "a");
  if (!f) return;
  fprintf(f, "%s\n", buf); fclose(f);
}

// 按 UTF-8 字符截断，避免把中文字符切一半（显示成 ?）
static std::string utf8_truncate(const std::string &s, size_t maxChars) {
  size_t cnt = 0, i = 0;
  while (i < s.size() && cnt < maxChars) {
    const unsigned char c = (unsigned char)s[i];
    size_t len = 1;
    if ((c & 0x80) == 0) len = 1;
    else if ((c & 0xE0) == 0xC0) len = 2;
    else if ((c & 0xF0) == 0xE0) len = 3;
    else if ((c & 0xF8) == 0xF0) len = 4;
    if (i + len > s.size()) break;
    i += len;
    ++cnt;
  }
  if (i >= s.size()) return s;
  return s.substr(0, i) + "…";
}

void putString(unsigned char *dst, std::string_view s) {
  std::memset(dst, 0, 24);
  if (s.size() <= 22) { dst[0] = (unsigned char)(s.size() << 1); std::memcpy(dst + 1, s.data(), s.size()); }
  else { dst[0] = 1; *(size_t *)(dst + 8) = s.size(); *(const char **)(dst + 16) = s.data(); }
}

bool setup_paths() {
  // 正常情况 on_load 会用 dladdr 的 native_mods/<实例>/ 路径自动识别当前实例。
  // 如果那条路识别不到（启动器路径变了），这里兜底：扫描所有实例，选 mods/DangoProbe
  // 里 libdangoprobe.so 最新的那个实例（刚被启动器装/启动的实例 mtime 最新）。
  const std::string base = "/sdcard/Android/media/org.levimc.launcher/minecraft";
  std::string best;
  long long best_t = -1;
  if (DIR *rd = opendir(base.c_str())) {
    while (struct dirent *e = readdir(rd)) {
      const std::string name = e->d_name;
      if (name == "." || name == ".." || name[0] == '.' || name == "_shared") continue;
      const std::string moddir = base + "/" + name + "/mods/DangoProbe";
      struct stat st{};
      if (stat(moddir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) continue;
      const std::string so = moddir + "/libdangoprobe.so";
      struct stat st2{};
      if (stat(so.c_str(), &st2) != 0) continue;
      const long long t = (long long)st2.st_mtime;
      if (t > best_t) { best_t = t; best = name; }
    }
    closedir(rd);
  }
  std::vector<std::string> dirs;
  if (!best.empty()) dirs.push_back(base + "/" + best + "/mods/DangoProbe/data");
  dirs.push_back(base + "/com.mojang.minecraftpe/mods/DangoProbe/data");
  const std::string inst = best.empty() ? std::string("com.mojang.minecraftpe") : best;
  dirs.push_back("/storage/emulated/0/Android/media/org.levimc.launcher/minecraft/" + inst + "/mods/DangoProbe/data");
  for (auto &d : dirs) {
    std::error_code ec;
    std::filesystem::create_directories(d, ec);
    std::string p = d + "/probe.log";
    FILE *f = fopen(p.c_str(), "a");
    if (f) { fclose(f); g_log_path = p; g_data_dir = d; return true; }
  }
  return false;
}

char g_build_id[64] = {};
constexpr const char *kExpectedBuildId = "e96ddd68541814923c35460f8b99f27a66c51232";

int lib_phdr_cb(struct dl_phdr_info *info, size_t, void *) {
  if (!info->dlpi_name || !std::strstr(info->dlpi_name, "libminecraftpe.so")) return 0;
  uintptr_t base = (uintptr_t)info->dlpi_addr;
  g_lib_base.store(base);
  for (int i = 0; i < info->dlpi_phnum; ++i) {
    const ElfW(Phdr) &ph = info->dlpi_phdr[i];
    if (ph.p_type != PT_NOTE) continue;
    const unsigned char *p = (const unsigned char *)(base + ph.p_vaddr);
    size_t remain = ph.p_memsz;
    while (remain >= sizeof(ElfW(Nhdr))) {
      const auto *nh = (const ElfW(Nhdr) *)p;
      size_t total = sizeof(ElfW(Nhdr)) + ((nh->n_namesz + 3) & ~3u) + ((nh->n_descsz + 3) & ~3u);
      if (!total || total > remain) break;
      const char *name = (const char *)(p + sizeof(ElfW(Nhdr)));
      if (nh->n_type == NT_GNU_BUILD_ID && nh->n_namesz >= 3 && std::strncmp(name, "GNU", 3) == 0) {
        const unsigned char *desc = p + sizeof(ElfW(Nhdr)) + ((nh->n_namesz + 3) & ~3u);
        size_t nn = nh->n_descsz > 32 ? 32 : nh->n_descsz;
        for (size_t k = 0; k < nn; ++k)
          snprintf(g_build_id + k * 2, sizeof(g_build_id) - k * 2, "%02x", desc[k]);
        return 1;
      }
      p += total; remain -= total;
    }
  }
  return 1;
}

// ---- ctor detour ----------------------------------------------------------
using CtorFn = void *(*)(void *, void *, void *, void *, void *, void *, void *, void *);
CtorFn g_ctor_orig = nullptr;

void *ctor_detour(void *self, void *a1, void *a2, void *a3, void *a4, void *a5, void *a6, void *a7) {
  void *ret = g_ctor_orig(self, a1, a2, a3, a4, a5, a6, a7);
  int n = g_ctor_calls.fetch_add(1) + 1;
  const uintptr_t self_raw = (uintptr_t)self;
  const uintptr_t self_u = untag(self_raw);
  const uintptr_t vptr = self_u ? *(uintptr_t *)self_u : 0;
  const uintptr_t lb = g_lib_base.load();
  // 放宽 vtable 校验：vptr 落在游戏库的只读数据区（vtable 所在）即认为是目标实例
  const bool vt_ok = (vptr >= lb + 0x10000000ULL && vptr < lb + 0x16000000ULL);
  if (vt_ok || vptr == lb + g_addrs.vt_listener) {
    // 关键：每次都更新为最新的相机实例（切换世界/进出服务器会重建相机对象）
    const uintptr_t prev_inst = g_inst.exchange(self_u);
    if (prev_inst == 0) {
      flog("ctor: FIRST instance=0x%llx raw=0x%llx (call #%d) vptr=0x%llx lib=0x%llx",
           (unsigned long long)self_u, (unsigned long long)self_raw, n, (unsigned long long)vptr,
           (unsigned long long)g_lib_base.load());
      unsigned char head[64];
      std::memcpy(head, (void *)self_u, sizeof(head));
      char hex[3 * 64 + 1]; int k = 0;
      for (int i = 0; i < 64; ++i) k += snprintf(hex + k, 4, "%02x", head[i]);
      flog("ctor: head64=%s", hex);
    } else if (prev_inst != self_u) {
      flog("ctor: instance switched 0x%llx -> 0x%llx (call #%d)",
           (unsigned long long)prev_inst, (unsigned long long)self_u, n);
    } else if (n <= 40 || n % 200 == 0) {
      flog("ctor: instance call #%d self=0x%llx vptr=0x%llx", n, (unsigned long long)self_u,
           (unsigned long long)vptr);
    }
  } else if (n <= 5) {
    flog("ctor: call #%d self=0x%llx vptr=0x%llx (not match)", n,
         (unsigned long long)(uintptr_t)self, (unsigned long long)vptr);
  }
  return ret;
}

// ---- 安全读实例内存（限制在其所在 mapping 内）+ 矩阵扫描 -------------------







// ---- 相机矩阵 -> 世界点投影 ------------------------------------------------
constexpr size_t kOffWorld = 0x7d8;   // 相机世界矩阵（row3 = 位置）
constexpr size_t kOffView  = 0xeb0;   // 世界->相机旋转（3x3，行）
constexpr size_t kOffProj  = 0xef0;   // 投影矩阵（列主序）
constexpr size_t kInstRead = 0x1000;

struct CameraSnapshot {
  float world[16];
  float view[16];
  float proj[16];
};

struct InstRange { uintptr_t start = 0, end = 0; bool valid = false; };
InstRange g_inst_range;

bool refresh_inst_range(uintptr_t inst) {
  if (FILE *m = fopen("/proc/self/maps", "r")) {
    char line[512];
    while (fgets(line, sizeof(line), m)) {
      unsigned long s = 0, e = 0;
      if (sscanf(line, "%lx-%lx", &s, &e) != 2) continue;
      if (s <= inst && inst < e) {
        g_inst_range = {s, e, true};
        fclose(m);
        return true;
      }
    }
    fclose(m);
  }
  return false;
}

// ===== 运行时自动探测相机（不依赖版本地址，适配 RTTI 被剥离的新版）=====
static thread_local sigjmp_buf g_scan_jb;
static thread_local volatile sig_atomic_t g_scan_active = 0;
static void scan_segv(int) {
  if (g_scan_active) siglongjmp(g_scan_jb, 1);
  signal(SIGSEGV, SIG_DFL);
  raise(SIGSEGV);
}
static void scan_install_guard() {
  static bool done = false;
  if (done) return;
  done = true;
  struct sigaction sa {};
  sa.sa_handler = scan_segv;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = SA_NODEFER;
  sigaction(SIGSEGV, &sa, nullptr);
  sigaction(SIGBUS, &sa, nullptr);
}
static inline bool fin(float v) { return std::isfinite(v) && std::fabs(v) < 1e9f; }
// 校验 3x3 旋转（按 4 字节步长取 V[0],V[4],V[8] 为一行的排布）
static bool rot_ok(const float *m) {
  for (int i = 0; i < 11; ++i) if (!fin(m[i])) return false;
  const float r0[3] = {m[0], m[4], m[8]};
  const float r1[3] = {m[1], m[5], m[9]};
  const float r2[3] = {m[2], m[6], m[10]};
  auto len = [](const float *v) { return std::sqrt(v[0]*v[0]+v[1]*v[1]+v[2]*v[2]); };
  auto dot = [](const float *a, const float *b) { return a[0]*b[0]+a[1]*b[1]+a[2]*b[2]; };
  const float l0 = len(r0), l1 = len(r1), l2 = len(r2);
  if (l0 < 0.9f || l0 > 1.1f || l1 < 0.9f || l1 > 1.1f || l2 < 0.9f || l2 > 1.1f) return false;
  if (std::fabs(dot(r0, r1)) > 0.12f || std::fabs(dot(r0, r2)) > 0.12f || std::fabs(dot(r1, r2)) > 0.12f) return false;
  return true;
}
static bool proj_ok(const float *p) {
  for (int i = 0; i < 16; ++i) if (!std::isfinite(p[i]) || std::fabs(p[i]) > 1e4f) return false;
  if (!fin(p[0]) || !fin(p[5]) || !fin(p[10]) || !fin(p[14])) return false;
  if (std::fabs(p[11] + 1.0f) > 0.15f || std::fabs(p[15]) > 0.05f) return false;
  if (p[0] < 0.05f || p[0] > 20.0f || p[5] < 0.05f || p[5] > 20.0f) return false;
  return true;
}
// 扫描可写内存寻找「view 3x3 旋转 + 紧随其后的 proj(-1 在 index11)」
static bool scan_find_camera(CameraSnapshot &out, uintptr_t *proj_addr_out) {
  scan_install_guard();
  FILE *mf = fopen("/proc/self/maps", "r");
  if (!mf) return false;
  char line[512];
  bool found = false;
  static int scan_try = 0;
  const int try_no = ++scan_try;
  if (try_no <= 3) flog("scan: attempt #%d", try_no);
  while (!found && fgets(line, sizeof(line), mf)) {
    uintptr_t lo = 0, hi2 = 0;
    char perms[8] = {0};
    char pathbuf[256] = {0};
    unsigned long off2 = 0, devmaj = 0, devmin = 0, ino = 0;
    const int gotn = sscanf(line, "%lx-%lx %7s %lx %lx:%lx %lu %255s",
                            &lo, &hi2, perms, &off2, &devmaj, &devmin, &ino, pathbuf);
    if (gotn < 3) continue;
    if (perms[0] != 'r' || perms[1] != 'w') continue;         // 只扫可写区
    if (hi2 - lo < 4096) continue;
    if (hi2 - lo > (uintptr_t)2 * 1024 * 1024 * 1024) continue;   // 跳过 >2GB 的可写映射
    // 只扫匿名/堆内存；跳过文件/设备映射（如 GPU、图形驱动），避免读到特殊映射
    if (gotn >= 8 && pathbuf[0]) {
      const char *pp = pathbuf;
      while (*pp == ' ') ++pp;
      if (strncmp(pp, "[anon", 5) != 0 && strncmp(pp, "[heap]", 6) != 0) continue;
    }
    if (g_scan_active) continue;
    g_scan_active = 1;
    if (sigsetjmp(g_scan_jb, 1) == 0) {
      const unsigned char *p = (const unsigned char *)lo;
      const unsigned char *end = (const unsigned char *)hi2;
      for (; p + 0xfc0 < end; ++p) {
        if (p[44] != 0x00 || p[45] != 0x00 || p[46] != 0x80 || p[47] != 0xBF) continue;   // -1.0f @ +44
        const uintptr_t P = (uintptr_t)p;
        const float *proj = (const float *)P;
        if (!proj_ok(proj)) continue;
        const float *view = (const float *)(P - 64);
        if (!rot_ok(view)) continue;
        const float *world = (const float *)(P - 0x718);
        if (!rot_ok(world)) continue;
        const float wx = world[12], wy = world[13], wz = world[14];
        if (!fin(wx) || !fin(wy) || !fin(wz)) continue;
        if (std::fabs(wx) > 3e7f || std::fabs(wz) > 3e7f || std::fabs(wy) > 1e5f) continue;
        std::memcpy(out.world, world, 64);
        std::memcpy(out.view, view, 64);
        std::memcpy(out.proj, proj, 64);
        if (proj_addr_out) *proj_addr_out = P;
        found = true;
        break;
      }
    }
    g_scan_active = 0;
  }
  fclose(mf);
  if (!found && try_no <= 3) flog("scan: no camera (attempt #%d)", try_no);
  return found;
}

bool read_camera(CameraSnapshot &cs) {
  // 未知版本：用运行时扫描的 proj 地址直接读取（带信号保护）
  if (g_auto_cam.load()) {
    static CameraSnapshot last_good{};
    static bool have_last = false;
    static int fail_cnt = 0;
    const uintptr_t P = g_auto_proj.load();
    if (P) {
      scan_install_guard();
      g_scan_active = 1;
      bool ok = false;
      if (sigsetjmp(g_scan_jb, 1) == 0) {
        const float *proj = (const float *)P;
        const float *view = (const float *)(P - 64);
        const float *world = (const float *)(P - 0x718);
        if (proj_ok(proj) && rot_ok(view) && rot_ok(world)) {
          std::memcpy(cs.world, world, 64);
          std::memcpy(cs.view, view, 64);
          std::memcpy(cs.proj, proj, 64);
          ok = true;
        }
      }
      g_scan_active = 0;
      if (ok) {
        have_last = true; fail_cnt = 0; last_good = cs;
        return true;
      }
      // 校验失败：不清缓存，等下一帧再试（累计失败后才重扫）
    }
    if (have_last && fail_cnt < 180) {   // 最多沿用 3 秒，避免真正失效后卡住
      ++fail_cnt;
      cs = last_good;
      return true;
    }
    static uint64_t last_scan_ms = 0;
    static int scan_fail = 0;   // 连续扫描失败次数（指数退避）
    const uint64_t now = (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    int scan_interval = 2000;
    {
      const int shift = scan_fail < 3 ? scan_fail : 3;
      scan_interval = 2000 << shift;   // 2s -> 4s -> 8s -> 16s
      if (scan_interval > 15000) scan_interval = 15000;
    }
    if (now - last_scan_ms < (uint64_t)scan_interval) return false;
    last_scan_ms = now;
    uintptr_t got = 0;
    if (scan_find_camera(cs, &got)) {
      g_auto_proj.store(got);
      have_last = true; fail_cnt = 0; last_good = cs;
      scan_fail = 0;
      flog("scan: camera found @0x%lx pos=(%.1f,%.1f,%.1f)", (long)got,
           cs.world[12], cs.world[13], cs.world[14]);
      return true;
    }
    if (scan_fail < 8) ++scan_fail;
    return false;
  }
  uintptr_t inst = g_inst.load();
  if (!inst) return false;
  if (!g_inst_range.valid || inst < g_inst_range.start ||
      inst + kInstRead > g_inst_range.end) {
    if (!refresh_inst_range(inst)) return false;
  }
  const uintptr_t lb = g_lib_base.load();
  const uintptr_t vptr = *(uintptr_t *)inst;
  // LevelRendererCamera / Listeners / Player 的 vtable 都在同一簇内
  constexpr uintptr_t kVtClusterLo = 0x13a55000;
  constexpr uintptr_t kVtClusterHi = 0x13a57000;
  if (vptr < lb + kVtClusterLo || vptr >= lb + kVtClusterHi) return false;
  std::memcpy(cs.world, (void *)(inst + kOffWorld), 64);
  std::memcpy(cs.view,  (void *)(inst + kOffView), 64);
  std::memcpy(cs.proj,  (void *)(inst + kOffProj), 64);
  return true;
}

// 世界点 -> HUD 像素坐标。返回 false 表示在相机后面
bool project_point(const CameraSnapshot &cs, float wx, float wy, float wz,
                   float hudW, float hudH, float &sx, float &sy, float &depth) {
  const float *W = cs.world;   // row3 = 相机位置；row0/row1/row2 = right/up/back
  const float *V = cs.view;    // 世界->相机旋转，行 = 相机基向量
  const float *P = cs.proj;    // 列主序: f=P[0], g=P[5]
  const float tx = W[12], ty = W[13], tz = W[14];
  const float dx = wx - tx, dy = wy - ty, dz = wz - tz;
  // p_cam = (p_world - t) * V
  const float xc = dx * V[0] + dy * V[4] + dz * V[8];
  const float yc = dx * V[1] + dy * V[5] + dz * V[9];
  const float zc = dx * V[2] + dy * V[6] + dz * V[10];
  if (zc >= -0.05f) return false;              // 在相机后/贴脸
  const float iw = 1.0f / (-zc);
  const float ndcX = P[0] * xc * iw;
  const float ndcY = P[5] * yc * iw;
  sx = (ndcX * 0.5f + 0.5f) * hudW;
  sy = (1.0f - (ndcY * 0.5f + 0.5f)) * hudH;
  depth = -zc;
  return true;
}




// ---- 从游戏 APK 里提取 hbui 资源（routes.json / html / css）----------------
#include <zlib.h>

struct ZipEntryInfo {
  std::string name;
  uint32_t method = 0;
  uint32_t comp_size = 0;
  uint32_t uncomp_size = 0;
  uint32_t local_off = 0;
};

bool extract_zip_matching(const char *apk_path, const std::string &out_dir,
                          const std::string &log_name) {
  FILE *f = fopen(apk_path, "rb");
  if (!f) { flog("apk: open failed %s", apk_path); return false; }
  fseek(f, 0, SEEK_END);
  long size = ftell(f);
  if (size < 100) { fclose(f); return false; }
  // 找 EOCD
  long tail = size > 0x20000 ? size - 0x20000 : 0;
  std::vector<unsigned char> buf(0x20000);
  fseek(f, tail, SEEK_SET);
  size_t got = fread(buf.data(), 1, buf.size(), f);
  long eocd = -1;
  for (long i = (long)got - 22; i >= 0; --i) {
    if (buf[i] == 0x50 && buf[i + 1] == 0x4b && buf[i + 2] == 0x05 && buf[i + 3] == 0x06) { eocd = tail + i; break; }
  }
  if (eocd < 0) { fclose(f); return false; }
  auto rd32 = [&](long off) { unsigned char b[4]; fseek(f, off, SEEK_SET); if (fread(b,1,4,f)!=4) return 0u; return (uint32_t)(b[0]|(b[1]<<8)|(b[2]<<16)|(b[3]<<24)); };
  auto rd16 = [&](long off) { unsigned char b[2]; fseek(f, off, SEEK_SET); if (fread(b,1,2,f)!=2) return 0u; return (uint32_t)(b[0]|(b[1]<<8)); };
  uint32_t cd_off = rd32(eocd + 16);
  uint32_t cd_count = rd16(eocd + 10);
  flog("apk: %s entries=%u cd=0x%x", apk_path, cd_count, cd_off);

  std::string listing;
  int extracted = 0;
  long p = cd_off;
  for (uint32_t e = 0; e < cd_count && e < 20000; ++e) {
    unsigned char h[46];
    fseek(f, p, SEEK_SET);
    if (fread(h, 1, 46, f) != 46) break;
    if (!(h[0]==0x50&&h[1]==0x4b&&h[2]==0x01&&h[3]==0x02)) break;
    uint32_t method = h[10]|(h[11]<<8);
    uint32_t comp = h[20]|(h[21]<<8)|(h[22]<<16)|((uint32_t)h[23]<<24);
    uint32_t uncomp = h[24]|(h[25]<<8)|(h[26]<<16)|((uint32_t)h[27]<<24);
    uint32_t nlen = h[28]|(h[29]<<8);
    uint32_t elen = h[30]|(h[31]<<8);
    uint32_t clen = h[32]|(h[33]<<8);
    uint32_t lho = h[42]|(h[43]<<8)|(h[44]<<16)|((uint32_t)h[45]<<24);
    std::vector<char> name(nlen + 1);
    fseek(f, p + 46, SEEK_SET);
    fread(name.data(), 1, nlen, f);
    name[nlen] = 0;
    std::string nm(name.data());
    p += 46 + nlen + elen + clen;

    if (nm.find("hbui/") == std::string::npos) continue;
    listing += nm + "\n";
    const bool want = (nm.find("routes") != std::string::npos && nm.size() > 5 &&
                       (nm.rfind(".json") == nm.size() - 5)) ||
                      (nm.size() > 5 && nm.rfind(".html") == nm.size() - 5);
    if (!want || extracted >= 30) continue;

    // 读 local header
    unsigned char lh[30];
    fseek(f, lho, SEEK_SET);
    if (fread(lh, 1, 30, f) != 30) continue;
    uint32_t lnlen = lh[26]|(lh[27]<<8);
    uint32_t lelen = lh[28]|(lh[29]<<8);
    long data_off = (long)lho + 30 + lnlen + lelen;
    std::vector<unsigned char> cbuf(comp ? comp : 1);
    fseek(f, data_off, SEEK_SET);
    if (fread(cbuf.data(), 1, comp, f) != comp) continue;
    std::vector<unsigned char> obuf(uncomp ? uncomp : 1);
    bool ok = false;
    if (method == 0) { std::memcpy(obuf.data(), cbuf.data(), comp < uncomp ? comp : uncomp); ok = true; }
    else if (method == 8) {
      z_stream zs{};
      if (inflateInit2(&zs, -15) == Z_OK) {
        zs.next_in = cbuf.data(); zs.avail_in = comp;
        zs.next_out = obuf.data(); zs.avail_out = uncomp;
        ok = (inflate(&zs, Z_FINISH) == Z_STREAM_END);
        inflateEnd(&zs);
      }
    }
    if (!ok) continue;
    std::string safe = nm;
    for (auto &ch : safe) if (ch == '/') ch = '_';
    std::string out = out_dir + "/apk_" + log_name + "_" + safe;
    if (FILE *of = fopen(out.c_str(), "wb")) {
      fwrite(obuf.data(), 1, uncomp, of);
      fclose(of);
      ++extracted;
      flog("apk: extracted %s (%u B)", nm.c_str(), uncomp);
    }
  }
  if (!listing.empty()) {
    std::string out = out_dir + "/apk_" + log_name + "_list.txt";
    if (FILE *of = fopen(out.c_str(), "wb")) { fwrite(listing.data(), 1, listing.size(), of); fclose(of); }
  }
  fclose(f);
  return extracted > 0;
}

void dump_apk_assets() {
  if (g_data_dir.empty()) return;
  std::vector<std::string> apks;
  if (FILE *m = fopen("/proc/self/maps", "r")) {
    char line[1024];
    while (fgets(line, sizeof(line), m)) {
      char path[512] = {};
      // 行格式 ... /path
      char *slash = strchr(line, '/');
      if (!slash) continue;
      std::snprintf(path, sizeof(path), "%s", slash);
      std::string s(path);
      while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
      if (s.size() > 4 && s.rfind(".apk") == s.size() - 4) {
        bool dup = false;
        for (auto &a : apks) if (a == s) dup = true;
        if (!dup) apks.push_back(s);
      }
    }
    fclose(m);
  }
  flog("apk: found %zu apk paths", apks.size());
  for (size_t i = 0; i < apks.size(); ++i) {
    flog("apk[%zu]: %s", i, apks[i].c_str());
    extract_zip_matching(apks[i].c_str(), g_data_dir, std::to_string(i));
  }
}


// ===========================================================================
// OreUI 资源服务：hook HybridResourceHandler::onResourceRequest（66.1 @ 0x9f841e0）
// 签名（来自 LHolo 安卓版反汇编）：
//   ResourceHandlerStatus onResourceRequest(this, ResourceRequest const& req,
//                                           ResourceResponse& resp)
//   - req 偏移 0：absoluteUrl（std::string，alternate libc++ 布局）
//   - resp 偏移 0：IAsyncResourceResponse*
//   - GetSpace  vtable+0x10 / SetStatus vtable+0x30 / SetHeader vtable+0x40
//   - 返回 0=Success, 1=Failure
// ===========================================================================
using OnResourceRequestFn = long (*)(void *, const void *, void *);
OnResourceRequestFn g_orig_onrequest = nullptr;

// 读取 alternate libc++ 布局的 std::string
std::string read_alt_string(const void *p) {
  if (!p) return {};
  auto *b = (const unsigned char *)p;
  if (b[0] & 1) {  // 长串：size@+8, data@+16
    size_t n = *(const size_t *)(b + 8);
    const char *d = *(const char *const *)(b + 16);
    if (!d || n > 4096) return {};
    return std::string(d, n);
  }
  size_t n = b[0] >> 1;  // 短串：len<<1, data@+1
  if (n > 22) return {};
  return std::string((const char *)b + 1, n);
}

bool read_file_text(const std::string &path, std::string &out) {
  FILE *f = fopen(path.c_str(), "rb");
  if (!f) return false;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (n < 0 || n > 4 * 1024 * 1024) { fclose(f); return false; }
  out.resize((size_t)n);
  size_t got = fread(&out[0], 1, out.size(), f);
  fclose(f);
  out.resize(got);
  return got > 0;
}

// 返回：0=Success 1=Failure -1=不接管（走原逻辑）
struct DangoSong { int id; const char *name; const char *artist; };
static const DangoSong kSongs[] = {
    {1403318151, "把回忆拼好给你", "王贰浪"},
    {186016,     "晴天",         "周杰伦"},
    {386538,     "夜曲",         "周杰伦"},
    {28815250,   "起风了",       "买辣椒也用券"},
    {1407551413, "句号",         "G.E.M.邓紫棋"},
};
constexpr int kSongCount = (int)(sizeof(kSongs) / sizeof(kSongs[0]));
std::atomic<int> g_song_idx{0};
std::atomic<int> g_song_id{1403318151};
std::atomic<bool> g_stream_mode{false};  // 在线流已停用（仅本地播放）
std::string g_local_audio_path;
static std::mutex g_title_mu;
static std::string g_now_title;
void set_now_title(const std::string &t) { std::lock_guard<std::mutex> lk(g_title_mu); g_now_title = t; }
std::string get_now_title() { std::lock_guard<std::mutex> lk(g_title_mu); return g_now_title; }
std::atomic<int> g_switch_req{-1};       // 切歌请求（>=0 表示目标索引）
std::atomic<int> g_seek_req{-1};         // 跳转请求（ms，<0 无）
std::atomic<int> g_volume{100};          // 0-100
std::atomic<bool> g_lyric_random{false}; // true=每条歌词随机出现几秒，false=常驻

// 菜单状态（JS 通过 /hbui/dango-cmd.js 查询/控制）
void on_play_pause(std::string_view, int, float);
void on_toggle_lyrics(std::string_view, int, float);
extern std::atomic<bool> g_menu_open;
extern std::atomic<bool> g_paused;
extern std::atomic<bool> g_ball_visible;
extern std::atomic<int> g_lyric_style;
extern std::atomic<int> g_lyric_scale;
extern std::atomic<int> g_ball_scale;
extern std::atomic<int> g_line_lead;
extern std::atomic<bool> g_online_lyrics;
extern std::atomic<bool> g_show_spectrum;
extern std::atomic<bool> g_show_player;
extern std::atomic<bool> g_show_cockpit;
extern std::atomic<int> g_cockpit_scale;
extern std::atomic<bool> g_cockpit_left;
extern jfloat g_overlay_w;
extern std::atomic<int> g_lyric_theme;
extern std::atomic<bool> g_show_trans;
extern std::atomic<bool> g_show_spectrum;
extern std::atomic<bool> g_show_player;
extern jfloat g_overlay_w;
extern std::atomic<int> g_lyric_scale;
extern std::atomic<int> g_ball_scale;
extern std::atomic<int> g_pos_ms;
extern std::atomic<int> g_dur_ms;
extern std::atomic<bool> g_audio_started;
extern std::atomic<bool> g_lyrics_on;
extern std::string g_cookie;
extern std::atomic<int> g_login_state;
extern std::mutex g_login_mu;
extern std::string g_qr_matrix;
extern int g_qr_size;
void audio_thread();
void build_qr();
void login_start();
void login_load_cookie();
std::atomic<bool> g_paused_js{false};
void *g_router_for_push = nullptr;
std::atomic<bool> g_route_ready{false};
long (*g_push_orig)(void *, void *, int) = nullptr;
std::string g_last_route;
std::mutex g_last_route_mu;
void restore_last_route();

void fill_alt_string(unsigned char *dst, const std::string &s) {
  std::memset(dst, 0, 24);
  if (s.size() <= 22) {
    dst[0] = (unsigned char)(s.size() << 1);
    std::memcpy(dst + 1, s.data(), s.size());
  } else {
    dst[0] = 1;
    *(size_t *)(dst + 8) = s.size();
    *(const char **)(dst + 16) = s.data();
  }
}

extern std::atomic<bool> g_menu_soft;
extern std::atomic<bool> g_menu_open;


// ===================== MD5 / AES-128-ECB（网易云 eapi 签名） =====================
struct Md5Ctx { uint32_t a, b, c, d; uint64_t len; unsigned char buf[64]; };
static const uint32_t MD5_K[64] = {
  0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
  0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
  0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
  0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
  0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
  0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
  0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
  0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391};
static const int MD5_S[64] = {
  7,12,17,22, 7,12,17,22, 7,12,17,22, 7,12,17,22,
  5,9,14,20, 5,9,14,20, 5,9,14,20, 5,9,14,20,
  4,11,16,23, 4,11,16,23, 4,11,16,23, 4,11,16,23,
  6,10,15,21, 6,10,15,21, 6,10,15,21, 6,10,15,21};
static void md5_block(Md5Ctx &c, const unsigned char *p) {
  uint32_t m[16];
  for (int i = 0; i < 16; ++i) m[i] = (uint32_t)p[i*4] | ((uint32_t)p[i*4+1] << 8) | ((uint32_t)p[i*4+2] << 16) | ((uint32_t)p[i*4+3] << 24);
  uint32_t a = c.a, b = c.b, cc = c.c, d = c.d;
  for (int i = 0; i < 64; ++i) {
    uint32_t f, g;
    if (i < 16) { f = (b & cc) | (~b & d); g = i; }
    else if (i < 32) { f = (d & b) | (~d & cc); g = (5 * i + 1) % 16; }
    else if (i < 48) { f = b ^ cc ^ d; g = (3 * i + 5) % 16; }
    else { f = cc ^ (b | ~d); g = (7 * i) % 16; }
    uint32_t tmp = d; d = cc; cc = b;
    b = b + (((a + f + MD5_K[i] + m[g]) << MD5_S[i]) | ((a + f + MD5_K[i] + m[g]) >> (32 - MD5_S[i])));
    a = tmp;
  }
  c.a += a; c.b += b; c.c += cc; c.d += d;
}
static std::string md5_hex(const std::string &) { return {}; }


// --- AES-128 加密（ECB） ---
static const unsigned char AES_SBOX[256] = {
0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16};
static unsigned char aes_mul2(unsigned char x) { return (unsigned char)((x << 1) ^ ((x & 0x80) ? 0x1b : 0)); }
static void aes_expand(const unsigned char *key, unsigned char rk[176]) {
  unsigned char rc = 1;
  memcpy(rk, key, 16);
  for (int i = 16; i < 176; i += 4) {
    unsigned char t[4] = {rk[i-4], rk[i-3], rk[i-2], rk[i-1]};
    if (i % 16 == 0) {
      unsigned char tmp = t[0];
      t[0] = AES_SBOX[t[1]] ^ rc; t[1] = AES_SBOX[t[2]]; t[2] = AES_SBOX[t[3]]; t[3] = AES_SBOX[tmp];
      rc = aes_mul2(rc);
    }
    for (int k = 0; k < 4; ++k) rk[i+k] = rk[i-16+k] ^ t[k];
  }
}
static void aes_encrypt_block(const unsigned char in[16], unsigned char out[16], const unsigned char rk[176]) {
  unsigned char s[16]; memcpy(s, in, 16);
  auto addrk = [&](int r) { for (int i = 0; i < 16; ++i) s[i] ^= rk[r*16+i]; };
  auto sub = [&]() { for (int i = 0; i < 16; ++i) s[i] = AES_SBOX[s[i]]; };
  auto shift = [&]() {
    unsigned char t[16];
    t[0]=s[0]; t[1]=s[5]; t[2]=s[10]; t[3]=s[15];
    t[4]=s[4]; t[5]=s[9]; t[6]=s[14]; t[7]=s[3];
    t[8]=s[8]; t[9]=s[13]; t[10]=s[2]; t[11]=s[7];
    t[12]=s[12]; t[13]=s[1]; t[14]=s[6]; t[15]=s[11];
    memcpy(s, t, 16);
  };
  auto mix = [&]() {
    for (int c = 0; c < 4; ++c) {
      unsigned char *p = s + c * 4;
      unsigned char a0 = p[0], a1 = p[1], a2 = p[2], a3 = p[3];
      unsigned char t = a0 ^ a1 ^ a2 ^ a3;
      p[0] ^= t ^ aes_mul2(a0 ^ a1);
      p[1] ^= t ^ aes_mul2(a1 ^ a2);
      p[2] ^= t ^ aes_mul2(a2 ^ a3);
      p[3] ^= t ^ aes_mul2(a3 ^ a0);
    }
  };
  addrk(0);
  for (int r = 1; r <= 10; ++r) { sub(); shift(); if (r != 10) mix(); addrk(r); }
  memcpy(out, s, 16);
}
static std::string aes128_ecb_hex(const std::string &, const std::string &) { return {}; }


// eapi 签名：path 形如 /api/ucenter/login/qrCode
static std::string eapi_params(const std::string &, const std::string &, const std::string &) { return {}; }


int serve_ours(const std::string &url_in, void *resp) {
  std::string url = url_in;
  std::string query;
  auto qpos = url.find('?');
  if (qpos != std::string::npos) { query = url.substr(qpos + 1); url = url.substr(0, qpos); }

  std::string contents, ctype;
  bool dynamic = false;
  if (url == "ui://./hbui/index.html") {
    if (!read_file_text(g_data_dir + "/ui_index_injected.html", contents) || contents.empty()) return 1;
    ctype = "text/html; charset=utf-8";
  } else if (url == "ui://./hbui/dango-menu.css") {
    if (!read_file_text(g_data_dir + "/dango-menu.css", contents) || contents.empty()) return 1;
    ctype = "text/css; charset=utf-8";
  } else if (url == "ui://./hbui/dango-menu.js") {
    if (!read_file_text(g_data_dir + "/dango-menu.js", contents) || contents.empty()) return 1;
    if (g_login_state.load() == 1 && query.find("poll") != std::string::npos) {
      build_qr();
      std::lock_guard<std::mutex> lk(g_login_mu);
      if (!g_qr_matrix.empty())
        contents += "window.__dangoState.qr=\"" + g_qr_matrix + "\";window.__dangoState.qrsize=" +
                    std::to_string(g_qr_size) + ";";
    }
    ctype = "application/javascript; charset=utf-8";
  } else if (url == "ui://./hbui/dango-cmd.js") {
    // 命令通道
    if (query.find("cmd=login") != std::string::npos) login_start();
    else if (query.find("cmd=logout") != std::string::npos) {
      { std::lock_guard<std::mutex> lk(g_login_mu); g_cookie.clear(); }
      remove((g_data_dir + "/cookies.txt").c_str());
      g_login_state.store(0);
    }
    else if (query.find("cmd=next") != std::string::npos) {
      int nx = (g_song_idx.load() + 1) % kSongCount; g_switch_req.store(nx);
    } else if (query.find("cmd=prev") != std::string::npos) {
      int nx = (g_song_idx.load() + kSongCount - 1) % kSongCount; g_switch_req.store(nx);
    } else if (query.find("cmd=seek") != std::string::npos) {
      auto p = query.find("ms=");
      if (p != std::string::npos) g_seek_req.store(std::atoi(query.c_str() + p + 3));
    } else if (query.find("cmd=vol") != std::string::npos) {
      auto p = query.find("v=");
      if (p != std::string::npos) g_volume.store(std::atoi(query.c_str() + p + 2));
    } else if (query.find("cmd=lyricmode") != std::string::npos) {
      g_lyric_random.store(!g_lyric_random.load());
    }
    else if (query.find("cmd=ball") != std::string::npos) {
      const bool v = !g_ball_visible.load();
      g_ball_visible.store(v);
      FILE *bf = fopen((g_data_dir + "/ball_hidden.flag").c_str(), v ? "rb" : "wb");
      if (bf) fclose(bf);
      if (!v) { /* 隐藏：写文件 */ FILE *mf = fopen((g_data_dir + "/ball_hidden.flag").c_str(), "wb"); if (mf) fclose(mf); }
      else remove((g_data_dir + "/ball_hidden.flag").c_str());
      flog("ball visible -> %d", (int)v);
    }
    else if (query.find("cmd=toggle") != std::string::npos) on_play_pause({}, 0, 0.0f);
    else if (query.find("cmd=lyrics") != std::string::npos) on_toggle_lyrics({}, 0, 0.0f);
    else if (query.find("cmd=style") != std::string::npos) {
      auto p = query.find("v=");
      if (p != std::string::npos) { int v = std::atoi(query.c_str() + p + 2); g_lyric_style.store(v); flog("cmd: style -> %d", v); }
    } else if (query.find("cmd=theme") != std::string::npos) {
      auto p = query.find("v=");
      if (p != std::string::npos) { int v = std::atoi(query.c_str() + p + 2); g_lyric_theme.store(v); flog("cmd: theme -> %d", v); }
    } else if (query.find("cmd=tr") != std::string::npos) {
      g_show_trans.store(!g_show_trans.load()); flog("cmd: trans -> %d", (int)g_show_trans.load());
    } else if (query.find("cmd=spec") != std::string::npos) {
      g_show_spectrum.store(!g_show_spectrum.load()); flog("cmd: spec -> %d", (int)g_show_spectrum.load());
    } else if (query.find("cmd=player") != std::string::npos) {
      g_show_player.store(!g_show_player.load()); flog("cmd: player -> %d", (int)g_show_player.load());
    } else if (query.find("cmd=lsize") != std::string::npos) {
      auto p = query.find("v=");
      if (p != std::string::npos) { int v = std::atoi(query.c_str() + p + 2); if(v<50)v=50; if(v>200)v=200; g_lyric_scale.store(v); flog("cmd: lsize -> %d", v); }
    } else if (query.find("cmd=bsize") != std::string::npos) {
      auto p = query.find("v=");
      if (p != std::string::npos) { int v = std::atoi(query.c_str() + p + 2); if(v<60)v=60; if(v>180)v=180; g_ball_scale.store(v); g_overlay_w = 144.0f*(float)v/100.0f; flog("cmd: bsize -> %d", v); }
    }
    else if (query.find("cmd=close") != std::string::npos) { g_menu_open.store(false); g_menu_soft.store(false); restore_last_route(); }
    contents = "window.__dangoState={open:" + std::string(g_menu_open.load() ? "true" : "false") +
               ",started:" + std::string(g_audio_started.load() ? "true" : "false") +
               ",paused:" + std::string(g_paused.load() ? "true" : "false") +
               ",lyrics:" + std::string(g_lyrics_on.load() ? "true" : "false") +
               ",pos:" + std::to_string(g_pos_ms.load() > 0 ? g_pos_ms.load() : 0) +
               ",dur:" + std::to_string(g_dur_ms.load()) +
               ",title:\"" + std::string(kSongs[g_song_idx.load() < kSongCount ? g_song_idx.load() : 0].name) +
               " - " + std::string(kSongs[g_song_idx.load() < kSongCount ? g_song_idx.load() : 0].artist) + "\"" +
               ",idx:" + std::to_string(g_song_idx.load()) +
               ",count:" + std::to_string(kSongCount) +
               ",vol:" + std::to_string(g_volume.load()) +
               ",lyricrandom:" + std::string(g_lyric_random.load() ? "true" : "false") +
               ",style:" + std::to_string(g_lyric_style.load()) +
               ",theme:" + std::to_string(g_lyric_theme.load()) +
               ",trans:" + (g_show_trans.load() ? "true" : "false") +
               ",spec:" + (g_show_spectrum.load() ? "true" : "false") +
               ",player:" + (g_show_player.load() ? "true" : "false") +
               ",lsize:" + std::to_string(g_lyric_scale.load()) +
               ",bsize:" + std::to_string(g_ball_scale.load()) +
               ",ball:" + std::string(g_ball_visible.load() ? "1" : "0") +
               ",login:" + std::to_string(g_login_state.load()) + "};";
    if (g_login_state.load() == 1 && query.find("poll") != std::string::npos) {
      build_qr();
      std::lock_guard<std::mutex> lk(g_login_mu);
      if (!g_qr_matrix.empty())
        contents += "window.__dangoState.qr=\"" + g_qr_matrix + "\";window.__dangoState.qrsize=" +
                    std::to_string(g_qr_size) + ";";
    }
    ctype = "application/javascript; charset=utf-8";
    dynamic = true;
  } else {
    return -1;
  }
  (void)dynamic;
  auto *target = *(void **)resp;
  if (!target) { flog("oreui: no response target"); return 1; }
  void *vtbl = *(void **)target;
  if (!vtbl) { flog("oreui: no vtable"); return 1; }
  auto fn_get_space = *(void **)((char *)vtbl + 0x10);
  auto fn_set_status = *(void **)((char *)vtbl + 0x30);
  auto fn_set_header = *(void **)((char *)vtbl + 0x40);
  if (!fn_get_space || !fn_set_status || !fn_set_header) { flog("oreui: missing vtable slots"); return 1; }
  using GetSpaceFn = void *(*)(void *, unsigned long);
  using SetStatusFn = void (*)(void *, int);
  using SetHeaderFn = void (*)(void *, const char *, const char *);
  void *dest = ((GetSpaceFn)fn_get_space)(target, (unsigned long)contents.size());
  if (!dest) { flog("oreui: GetSpace null"); return 1; }
  std::memcpy(dest, contents.data(), contents.size());
  ((SetStatusFn)fn_set_status)(target, 200);
  ((SetHeaderFn)fn_set_header)(target, "Content-Type", ctype.c_str());
  ((SetHeaderFn)fn_set_header)(target, "Cache-Control", "no-store");
  if (url != "ui://./hbui/dango-cmd.js") flog("oreui: served %s (%zu bytes)", url.c_str(), contents.size());
  return 0;
}

// ---- 自绘球的触摸（hook onTouchEventNative，JNI MotionEvent） ----------------
std::atomic<float> g_ball_x{-1.0f}, g_ball_y{-1.0f};  // -1 = 自动位置
std::atomic<bool> g_ball_drag{false};
std::atomic<bool> g_ball_consumed{false};
float g_ball_grab_dx = 0, g_ball_grab_dy = 0;
float g_ball_down_x = 0, g_ball_down_y = 0;
float g_ball_r = 52.0f;
void toggle_menu();
void nm_update(JNIEnv *env);
void nm_tap(JNIEnv *env, float x, float y);
extern int g_nm_page;
static std::atomic<bool> g_nm_pb_drag{false};
static void nm_pb_touch(JNIEnv *env, float x, bool commit);
static bool nm_pb_hit(float x, float y);
int nm_hit_test(float x, float y);
extern std::atomic<int> g_preview_until;
static void scan_local_music();
static void auto_import_music();
static void extract_zips_in_music_dir();
extern std::atomic<bool> g_lyric_reset;
static void clear_lyrics_now();
extern std::atomic<bool> g_lyric_blank;
static void play_local_track(int i);
void play_local_ncm(const std::string &path);
extern std::vector<std::pair<std::string, std::string>> g_local_tracks;
int g_local_page = 0;
std::atomic<bool> g_local_delete_mode{false};
std::atomic<int> g_local_cur{-1};   // 当前本地曲目索引（-1 = 在线）
std::atomic<int> g_local_pending{ -1 };
// 共享音乐目录（所有实例共用，实例外）：优先 Android/media 下，其次 Download
std::string g_shared_music;
void resolve_shared_music_dir();
std::string g_fs_notice;
long long g_fs_notice_until = 0;
bool ensure_shared_music_dir(std::string &out_path);
void query_display_size(JNIEnv *env);

using AMGetActionFn = int (*)(void *, void *);
using AMGetXFn = float (*)(void *, void *, int);
using AMGetYFn = float (*)(void *, void *, int);
using AMGetCountFn = long (*)(void *, void *);
AMGetActionFn p_get_action = nullptr;
AMGetXFn p_get_x = nullptr;
AMGetYFn p_get_y = nullptr;
AMGetCountFn p_get_count = nullptr;

void load_amotion() {
  static bool done = false;
  if (done) return;
  done = true;
  void *h = dlopen("libandroid.so", RTLD_NOW);
  if (!h) { flog("touch: libandroid dlopen failed"); return; }
  p_get_action = (AMGetActionFn)dlsym(h, "AMotionEvent_getAction");
  p_get_x = (AMGetXFn)dlsym(h, "AMotionEvent_getX");
  p_get_y = (AMGetYFn)dlsym(h, "AMotionEvent_getY");
  p_get_count = (AMGetCountFn)dlsym(h, "AMotionEvent_getPointerCount");
  flog("touch: amotion action=%p x=%p y=%p", (void *)p_get_action, (void *)p_get_x, (void *)p_get_y);
}

using TouchFn = long (*)(void *, void *, long, void *, int, int, int, int, int, long, long,
                         int, int, int, int, int, int, int, float, float);
TouchFn g_touch_orig = nullptr;

// 返回 1 = 我们消费了这次触摸，0 = 交给游戏
// ---- 启动器全局触摸桥：hook 导出的 PreloaderInput.nativeOnTouch --------------
using PreloaderTouchFn = bool (*)(void *, void *, int, int, float, float, int);
void overlay_move(float x, float y);
extern jfloat g_overlay_w;
PreloaderTouchFn g_pl_touch_orig = nullptr;
std::atomic<int> g_ptouch_down_x{-1}, g_ptouch_down_y{-1};
std::atomic<bool> g_ball_dragging{false};
std::atomic<bool> g_ball_moved{false};

void toggle_menu();
void nm_tap(JNIEnv *env, float x, float y);
void query_display_size(JNIEnv *env);

std::atomic<int> g_phys_w{0}, g_phys_h{0};

void query_display_size(JNIEnv *env) {
  if (!env || g_phys_w.load() > 0) return;
  jclass at = env->FindClass("android/app/ActivityThread");
  if (!at) { env->ExceptionClear(); return; }
  jmethodID cur = env->GetStaticMethodID(at, "currentApplication", "()Landroid/app/Application;");
  jobject app = cur ? env->CallStaticObjectMethod(at, cur) : nullptr;
  if (env->ExceptionCheck()) { env->ExceptionClear(); return; }
  if (!app) return;
  jclass ctx = env->FindClass("android/content/Context");
  jmethodID resM = env->GetMethodID(ctx, "getResources", "()Landroid/content/res/Resources;");
  jobject res = env->CallObjectMethod(app, resM);
  jclass resCls = env->FindClass("android/content/res/Resources");
  jmethodID dmM = env->GetMethodID(resCls, "getDisplayMetrics", "()Landroid/util/DisplayMetrics;");
  jobject dm = env->CallObjectMethod(res, dmM);
  jclass dmCls = env->FindClass("android/util/DisplayMetrics");
  jfieldID wf = env->GetFieldID(dmCls, "widthPixels", "I");
  jfieldID hf = env->GetFieldID(dmCls, "heightPixels", "I");
  if (wf && hf) {
    g_phys_w.store(env->GetIntField(dm, wf));
    g_phys_h.store(env->GetIntField(dm, hf));
    flog("display: %dx%d", g_phys_w.load(), g_phys_h.load());
  }
  if (env->ExceptionCheck()) env->ExceptionClear();
}

// 把球限制在屏幕内（整颗球可见，同时允许贴到屏幕边缘）
static void clamp_ball_to_screen(float &x, float &y) {
  const float pw = (float)g_phys_w.load();
  const float ph = (float)g_phys_h.load();
  const float r = g_overlay_w * 0.5f;
  if (pw > 0) x = std::fmax(r, std::fmin(pw - r, x));
  if (ph > 0) y = std::fmax(r, std::fmin(ph - r, y));
}

void overlay_create(JNIEnv *env);
static void jni_log_exception(JNIEnv *env, const char *where);
static JNIEnv *ui_env();
void overlay_ensure(JNIEnv *env);
void overlay_refresh(JNIEnv *env);
extern std::atomic<bool> g_overlay_ready;
extern std::atomic<bool> g_overlay_tried;

extern std::atomic<bool> g_nm_on;
extern jobject g_nm_root, g_nm_wm, g_nm_wmp;
void nm_selfheal(JNIEnv *env);
void nm_close(JNIEnv *env);
std::atomic<bool> g_nm_native_touch{false};
jobject g_tap_listener = nullptr;
void tap_native(JNIEnv *env, jclass cls, jint id);
void nm_tap(JNIEnv *env, float x, float y);
void apply_eq(JNIEnv *env);
extern std::mutex g_nm_mu;
extern jobject g_overlay_view;
extern jobject g_overlay_activity;
extern jobject g_overlay_container;
extern bool g_overlay_system;
extern jobject g_overlay_wm, g_overlay_wmp;
extern bool g_overlay_use_wm;

// 读取 View 在屏幕上的左上角坐标
static bool read_view_screen_pos(JNIEnv *env, jobject view, float &sx, float &sy) {
  sx = sy = 0;
  if (!env || !view) return false;
  jclass vc = env->FindClass("android/view/View");
  jmethodID gl = vc ? env->GetMethodID(vc, "getLocationOnScreen", "([I)V") : nullptr;
  if (!gl) { if (env->ExceptionCheck()) env->ExceptionClear(); return false; }
  jintArray arr = env->NewIntArray(2);
  if (!arr) { if (env->ExceptionCheck()) env->ExceptionClear(); return false; }
  env->CallVoidMethod(view, gl, arr);
  if (env->ExceptionCheck()) env->ExceptionClear();
  jint v[2] = {0, 0};
  env->GetIntArrayRegion(arr, 0, 2, v);
  env->DeleteLocalRef(arr);
  sx = (float)v[0]; sy = (float)v[1];
  return true;
}

// 窗口坐标原点在屏幕上的偏移（不同机型/挖孔/宽高比下不一样，不能用固定值）
std::atomic<float> g_menu_off_x{0.0f}, g_menu_off_y{0.0f};
std::atomic<float> g_ball_off_x{0.0f}, g_ball_off_y{0.0f};

static void refresh_menu_offset(JNIEnv *env) {
  float sx = 0, sy = 0;
  if (read_view_screen_pos(env, g_nm_root, sx, sy)) {
    const float ox = sx, oy = sy;
    if (std::fabs(ox - g_menu_off_x.load()) > 0.5f || std::fabs(oy - g_menu_off_y.load()) > 0.5f) {
      g_menu_off_x.store(ox); g_menu_off_y.store(oy);
      flog("nmenu: window offset=(%.0f,%.0f)", ox, oy);
    }
  }
}

static void refresh_ball_offset(JNIEnv *env) {
  float sx = 0, sy = 0;
  if (!read_view_screen_pos(env, g_overlay_view, sx, sy)) return;
  const float ox = sx - (g_ball_x.load() - g_overlay_w * 0.5f);
  const float oy = sy - (g_ball_y.load() - g_overlay_w * 0.5f);
  g_ball_off_x.store(ox); g_ball_off_y.store(oy);
}

bool pl_touch_detour(void *env, void *self, int action, int pointerId, float x, float y, int extra) {
  if (!g_overlay_ready.load()) {
    static std::atomic<long long> last_try{0};
    const long long nowms = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    if (nowms - last_try.load() > 1200) { last_try.store(nowms); overlay_create((JNIEnv *)env); }
  } else if (g_overlay_ready.load() && (action & 0xff) == 0) {
    static std::atomic<long long> last_refresh{0};
    const long long nowms = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    if (nowms - last_refresh.load() > 1500) {
      last_refresh.store(nowms);
      overlay_refresh((JNIEnv *)env);
    }
  }
  static std::atomic<int> n{0};
  const int idx = n.fetch_add(1) + 1;
  if (idx <= 12) flog("pltouch #%d action=%d id=%d x=%.1f y=%.1f extra=%d", idx, action, pointerId, x, y, extra);
  bool consumed = false;
  if ((action & 0xff) == 0) {
  }
  if ((action & 0xff) == 0) {
    JNIEnv *e2 = (JNIEnv *)env;
    nm_selfheal(e2);
  }
  if (g_overlay_use_wm && g_overlay_view && (action & 0xff) == 0) {
    JNIEnv *e2 = (JNIEnv *)env;
    jclass vc = e2->FindClass("android/view/View");
    jmethodID gw = vc ? e2->GetMethodID(vc, "getWidth", "()I") : nullptr;
    jmethodID gh = vc ? e2->GetMethodID(vc, "getHeight", "()I") : nullptr;
    jmethodID vis = vc ? e2->GetMethodID(vc, "getVisibility", "()I") : nullptr;
    jmethodID att = vc ? e2->GetMethodID(vc, "isAttachedToWindow", "()Z") : nullptr;
    int w2 = gw ? e2->CallIntMethod(g_overlay_view, gw) : -1;
    int h2 = gh ? e2->CallIntMethod(g_overlay_view, gh) : -1;
    int v2 = vis ? e2->CallIntMethod(g_overlay_view, vis) : -1;
    bool a2 = att ? (e2->CallBooleanMethod(g_overlay_view, att) == JNI_TRUE) : false;
    if (e2->ExceptionCheck()) e2->ExceptionClear();
    static std::atomic<int> dbg{0};
    if (dbg.fetch_add(1) < 6) flog("wmball diag: %dx%d vis=%d attached=%d", w2, h2, v2, (int)a2);
  }
  // 原生悬浮窗菜单打开时：所有触摸由我们处理（完全挡住游戏）
  if (g_nm_on.load()) {
    const int masked = action & 0xff;
    if (masked == 0) { refresh_menu_offset((JNIEnv *)env); refresh_ball_offset((JNIEnv *)env); }
    const float mox = g_menu_off_x.load(), moy = g_menu_off_y.load();
    const float cx_touch = x - mox;   // 屏幕坐标 -> 菜单窗口内坐标
    const float cy_touch = y - moy;
    static std::atomic<int> nm_down_x3{0}, nm_down_y3{0}, nm_down_id{0};
    if (masked == 0) {
      nm_down_x3.store((int)cx_touch);
      nm_down_y3.store((int)cy_touch);
      if (g_nm_page == 0 && nm_pb_hit(cx_touch, cy_touch)) {
        g_nm_pb_drag.store(true);
        nm_down_id.store(0);
        nm_pb_touch((JNIEnv *)env, cx_touch, false);
        flog("nmenu: pb down at (%.0f,%.0f)", cx_touch, cy_touch);
        return true;
      }
      g_nm_pb_drag.store(false);
      const int did0 = nm_hit_test(cx_touch, cy_touch);
      nm_down_id.store(did0);
      flog("touch down raw=(%.0f,%.0f) corrected=(%.0f,%.0f) -> id=%d", x, y, cx_touch, cy_touch, did0);
      return true;
    }
    if (masked == 2) {
      if (g_nm_pb_drag.load() && g_nm_page == 0) nm_pb_touch((JNIEnv *)env, cx_touch, false);
      return true;
    }
    if (masked == 1) {
      if (g_nm_pb_drag.exchange(false)) {
        nm_pb_touch((JNIEnv *)env, cx_touch, true);
        nm_down_id.store(0);
        return true;
      }
      const float tapx = (float)nm_down_x3.load();
      const float tapy = (float)nm_down_y3.load();
      const int dx = (int)cx_touch - (int)tapx;
      const int dy = (int)cy_touch - (int)tapy;
      const int did = nm_down_id.load();
      // 点球 → 关闭菜单（按下在球附近且几乎没移动）
      {
        const float rawx = tapx + mox, rawy = tapy + moy;   // 按下时的屏幕坐标
        const float bx2 = g_ball_x.load() + g_ball_off_x.load();
        const float by2 = g_ball_y.load() + g_ball_off_y.load();
        const float bdx = rawx - bx2, bdy = rawy - by2;
        const float br = g_overlay_w * 0.55f + 24.0f;
        if (bdx * bdx + bdy * bdy <= br * br && dx * dx + dy * dy < 40 * 40) {
          flog("nmenu: tap ball -> close");
          nm_close((JNIEnv *)env);
          nm_down_id.store(0);
          return true;
        }
      }
      // 按下与抬起都落在同一个按钮内才触发（防滑动误触）
      flog("touch up raw=(%.0f,%.0f) downid=%d moved=%d", x, y, did,
           (int)std::sqrt((double)(dx * dx + dy * dy)));
      if (did > 0 && dx * dx + dy * dy < 50 * 50) {
        nm_tap((JNIEnv *)env, tapx, tapy);
      }
      nm_down_id.store(0);
      return true;
    }
    return true;
  }
  query_display_size((JNIEnv *)env);
  auto s = pl::modmenu::getHudSurfaceSize();
  const float sw = s.width > 0 ? s.width : 1920.0f;
  const float sh = s.height > 0 ? s.height : 1080.0f;
  const float pw = (float)(g_phys_w.load() > 0 ? g_phys_w.load() : (int)sw);
  const float ph = (float)(g_phys_h.load() > 0 ? g_phys_h.load() : (int)sh);
  float bx = g_ball_x.load(), by = g_ball_y.load();
  if (bx < 0 || by < 0) { bx = pw * 0.06f; by = ph * 0.10f; g_ball_x.store(bx); g_ball_y.store(by); }   // 默认左上角
  if ((action & 0xff) == 0) refresh_ball_offset((JNIEnv *)env);
  const float box = g_ball_off_x.load(), boy = g_ball_off_y.load();
  const float bx_s = bx + box, by_s = by + boy;   // 球在屏幕上的中心
  const float r = g_overlay_w * 0.55f + 20.0f;   // 球点击范围（仅略大于球体，避免点到球旁边也触发）
  const int masked = action & 0xff;
  if (pointerId == 0) {
    if (masked == 0) {
      const float dx = x - bx_s, dy = y - by_s;
      if (n <= 12) flog("pltouch down: ball=(%.0f,%.0f) touch=(%.0f,%.0f) dist2=%.0f", bx, by, x, y, dx * dx + dy * dy);
      if (dx * dx + dy * dy <= r * r) {
        g_ball_dragging.store(true);
        g_ball_moved.store(false);
        g_ptouch_down_x.store((int)x);
        g_ptouch_down_y.store((int)y);
        g_ball_grab_dx = dx;   // 手指相对球屏幕中心的偏移（拖动时保持，球不会跳到手指上）
        g_ball_grab_dy = dy;
        consumed = true;
      }
    } else if (masked == 2 && g_ball_dragging.load()) {
      const int mdx = (int)x - g_ptouch_down_x.load();
      const int mdy = (int)y - g_ptouch_down_y.load();
      if (!g_ball_moved.load() && mdx * mdx + mdy * mdy < 18 * 18) { consumed = true; return true; }  // 点按小抖动不算拖动
      g_ball_moved.store(true);
      // 手指屏幕坐标 → 球中心屏幕坐标（保持抓取偏移，限制在屏幕内）→ 窗口内坐标
      const float half = g_overlay_w * 0.5f;
      float sx = x - g_ball_grab_dx, sy = y - g_ball_grab_dy;
      if (pw > 0) sx = std::fmax(half, std::fmin(pw - half, sx));
      if (ph > 0) sy = std::fmax(half, std::fmin(ph - half, sy));
      const float nx = sx - box, ny = sy - boy;
      g_ball_x.store(nx);
      g_ball_y.store(ny);
      overlay_move(nx, ny);
      consumed = true;
    } else if (masked == 1 && g_ball_dragging.load()) {
      const bool moved = g_ball_moved.load();
      g_ball_dragging.store(false);
      g_ball_moved.store(false);
      const int dx = (int)x - g_ptouch_down_x.load();
      const int dy = (int)y - g_ptouch_down_y.load();
      if (!moved && dx * dx + dy * dy < 44 * 44) {
        flog("ball: tap -> toggle menu");
        toggle_menu();   // 点击容差放宽
      }
      consumed = true;
    }
  }
  if (consumed) return true;
  if (g_pl_touch_orig) return g_pl_touch_orig(env, self, action, pointerId, x, y, extra);
  return false;
}

// ===== 文件导入（系统文件选择器 → 复制到 data/music） =====
void (*g_doc_result_orig)(void *, void *, int, void *, void *, void *) = nullptr;

std::string jstr(JNIEnv *env, void *s) {
  if (!env || !s) return {};
  jstring js = (jstring)s;
  const char *c = env->GetStringUTFChars(js, nullptr);
  std::string out = c ? c : "";
  if (c) env->ReleaseStringUTFChars(js, c);
  if (env->ExceptionCheck()) env->ExceptionClear();
  return out;
}

std::atomic<bool> g_import_pending{false};

// 校验音频/歌词扩展名
static bool import_ext_ok(const std::string &nameIn) {
  std::string low = nameIn;
  for (auto &c : low) c = (char)tolower((unsigned char)c);
  auto ends = [&](const char *suf) {
    const size_t n = strlen(suf);
    return low.size() > n && low.compare(low.size() - n, n, suf) == 0;
  };
  return ends(".mp3") || ends(".m4a") || ends(".ogg") || ends(".flac") ||
         ends(".ncm") || ends(".lrc") || ends(".wav") || ends(".aac");
}

// 从 zip 流里解压所有音频/歌词到 data/music，返回导入文件数
static int import_zip_stream(JNIEnv *env, jobject inStream, const std::string &outDir) {
  if (!env || !inStream) return 0;
  jclass bisCls = env->FindClass("java/io/BufferedInputStream");
  jmethodID bisCtor = bisCls ? env->GetMethodID(bisCls, "<init>", "(Ljava/io/InputStream;)V") : nullptr;
  jobject bis = bisCtor ? env->NewObject(bisCls, bisCtor, inStream) : nullptr;
  if (!bis) { env->ExceptionClear(); return 0; }
  jclass zisCls = env->FindClass("java/util/zip/ZipInputStream");
  jmethodID zisCtor = zisCls ? env->GetMethodID(zisCls, "<init>", "(Ljava/io/InputStream;)V") : nullptr;
  jobject zis = zisCtor ? env->NewObject(zisCls, zisCtor, bis) : nullptr;
  if (!zis) { env->ExceptionClear(); return 0; }
  jmethodID nextEntry = env->GetMethodID(zisCls, "getNextEntry", "()Ljava/util/zip/ZipEntry;");
  jmethodID readM = env->GetMethodID(zisCls, "read", "([B)I");
  jclass entCls = env->FindClass("java/util/zip/ZipEntry");
  jmethodID getName = entCls ? env->GetMethodID(entCls, "getName", "()Ljava/lang/String;") : nullptr;
  jclass isCls = env->FindClass("java/io/InputStream");
  jbyteArray buf = env->NewByteArray(65536);
  std::string tmp(65536, '\0');
  std::string dir = outDir.empty() ? (g_data_dir + "/music") : outDir;
  system(("mkdir -p \"" + dir + "\"").c_str());
  int count = 0;
  for (int guard = 0; guard < 2000; ++guard) {
    jobject ent = env->CallObjectMethod(zis, nextEntry);
    if (!ent || env->ExceptionCheck()) { env->ExceptionClear(); break; }
    std::string entName;
    if (getName) {
      jstring js = (jstring)env->CallObjectMethod(ent, getName);
      if (js) {
        const char *c = env->GetStringUTFChars(js, nullptr);
        if (c) { entName = c; env->ReleaseStringUTFChars(js, c); }
      }
    }
    if (entName.empty() || entName.back() == '/') continue;
    std::string base = entName;
    { size_t sl = base.rfind('/'); if (sl != std::string::npos) base = base.substr(sl + 1); }
    if (!import_ext_ok(base)) continue;
    const std::string outPath = dir + "/" + base;
    std::FILE *of = fopen(outPath.c_str(), "wb");
    if (!of) continue;
    size_t total = 0;
    for (;;) {
      jint n = env->CallIntMethod(zis, readM, buf);
      if (env->ExceptionCheck()) { env->ExceptionClear(); break; }
      if (n <= 0) break;
      env->GetByteArrayRegion(buf, 0, n, (jbyte *)&tmp[0]);
      fwrite(tmp.data(), 1, (size_t)n, of);
      total += (size_t)n;
    }
    fclose(of);
    if (total > 512) { ++count; flog("import(zip): %s (%zu bytes)", base.c_str(), total); }
    else std::remove(outPath.c_str());
  }
  jmethodID zisClose = env->GetMethodID(zisCls, "close", "()V");
  if (zisClose) env->CallVoidMethod(zis, zisClose);
  if (env->ExceptionCheck()) env->ExceptionClear();
  return count;
}

bool copy_content_uri_to_music(JNIEnv *env, jobject activity, const std::string &uri_str) {
  if (!env || !activity) return false;
  jclass actCls = env->FindClass("android/app/Activity");
  jmethodID gcr = actCls ? env->GetMethodID(actCls, "getContentResolver", "()Landroid/content/ContentResolver;") : nullptr;
  jobject resolver = gcr ? env->CallObjectMethod(activity, gcr) : nullptr;
  if (!resolver) { env->ExceptionClear(); return false; }
  jclass uriCls = env->FindClass("android/net/Uri");
  jmethodID parse = uriCls ? env->GetStaticMethodID(uriCls, "parse", "(Ljava/lang/String;)Landroid/net/Uri;") : nullptr;
  jobject uri = parse ? env->CallStaticObjectMethod(uriCls, parse, env->NewStringUTF(uri_str.c_str())) : nullptr;
  if (!uri) { env->ExceptionClear(); return false; }
  // 文件名：查询 _display_name
  std::string name;
  {
    jclass resCls = env->FindClass("android/content/ContentResolver");
    jclass strCls = env->FindClass("java/lang/String");
    jobjectArray proj = env->NewObjectArray(1, strCls, env->NewStringUTF("_display_name"));
    jmethodID query = resCls ? env->GetMethodID(resCls, "query",
        "(Landroid/net/Uri;[Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;)Landroid/database/Cursor;") : nullptr;
    jobject cur = query ? env->CallObjectMethod(resolver, query, uri, proj, nullptr, nullptr, nullptr) : nullptr;
    if (cur) {
      jclass curCls = env->FindClass("android/database/Cursor");
      jmethodID moveFirst = curCls ? env->GetMethodID(curCls, "moveToFirst", "()Z") : nullptr;
      jmethodID getStr = curCls ? env->GetMethodID(curCls, "getString", "(I)Ljava/lang/String;") : nullptr;
      if (moveFirst && getStr && env->CallBooleanMethod(cur, moveFirst) == JNI_TRUE) {
        jstring nm = (jstring)env->CallObjectMethod(cur, getStr, 0);
        if (nm) { const char *c = env->GetStringUTFChars(nm, nullptr); if (c) { name = c; env->ReleaseStringUTFChars(nm, c); } }
      }
      jmethodID closeM = curCls ? env->GetMethodID(curCls, "close", "()V") : nullptr;
      if (closeM) env->CallVoidMethod(cur, closeM);
      if (env->ExceptionCheck()) env->ExceptionClear();
    }
  }
  if (name.empty()) name = "import_" + std::to_string((long long)time(nullptr)) + ".mp3";
  // 打开输入流复制
  jclass resCls2 = env->FindClass("android/content/ContentResolver");
  jmethodID openIS = resCls2 ? env->GetMethodID(resCls2, "openInputStream", "(Landroid/net/Uri;)Ljava/io/InputStream;") : nullptr;
  jobject is = openIS ? env->CallObjectMethod(resolver, openIS, uri) : nullptr;
  if (!is) { env->ExceptionClear(); flog("import: openInputStream fail %s", name.c_str()); return false; }
  std::string dir = g_data_dir + "/music";
  system(("mkdir -p \"" + dir + "\"").c_str());
  // zip 压缩包：解压导入
  {
    std::string low = name;
    for (auto &c : low) c = (char)tolower((unsigned char)c);
    if (low.size() > 4 && low.compare(low.size() - 4, 4, ".zip") == 0) {
      const int cnt = import_zip_stream(env, is, "");
      jclass isClsZ = env->FindClass("java/io/InputStream");
      jmethodID closeZ = isClsZ ? env->GetMethodID(isClsZ, "close", "()V") : nullptr;
      if (closeZ) env->CallVoidMethod(is, closeZ);
      if (env->ExceptionCheck()) env->ExceptionClear();
      flog("import: zip extracted %d files", cnt);
      return cnt > 0;
    }
  }
  std::string outPath = dir + "/" + name;
  std::FILE *of = fopen(outPath.c_str(), "wb");
  if (!of) { env->ExceptionClear(); flog("import: write fail %s", outPath.c_str()); return false; }
  jclass isCls = env->FindClass("java/io/InputStream");
  jmethodID readM = isCls ? env->GetMethodID(isCls, "read", "([B)I") : nullptr;
  jbyteArray buf = env->NewByteArray(65536);
  std::string tmp(65536, '\0');
  size_t total = 0;
  while (readM) {
    jint n = env->CallIntMethod(is, readM, buf);
    if (n <= 0 || env->ExceptionCheck()) { env->ExceptionClear(); break; }
    env->GetByteArrayRegion(buf, 0, n, (jbyte *)&tmp[0]);
    fwrite(tmp.data(), 1, (size_t)n, of);
    total += (size_t)n;
  }
  fclose(of);
  jmethodID closeM2 = isCls ? env->GetMethodID(isCls, "close", "()V") : nullptr;
  if (closeM2) env->CallVoidMethod(is, closeM2);
  if (env->ExceptionCheck()) env->ExceptionClear();
  // 校验格式：只保留音频与歌词
  {
    std::string low = name;
    for (auto &c : low) c = (char)tolower((unsigned char)c);
    auto ends = [&](const char *suf) {
      const size_t n = strlen(suf);
      return low.size() > n && low.compare(low.size() - n, n, suf) == 0;
    };
    const bool okType = import_ext_ok(name);
    if (!okType) {
      std::remove(outPath.c_str());
      flog("import: rejected non-audio file %s", name.c_str());
      return false;
    }
  }
  flog("import: %s -> %s (%zu bytes)", name.c_str(), outPath.c_str(), total);
  return total > 0;
}

void import_picker_detour(void *env, void *thiz, int a2, void *s3, void *s4, void *s5) {
  JNIEnv *e = (JNIEnv *)env;
  if (g_doc_result_orig) g_doc_result_orig(env, thiz, a2, s3, s4, s5);
  std::string v3 = jstr(e, s3), v4 = jstr(e, s4), v5 = jstr(e, s5);
  flog("doc result: a2=%d s3='%s' s4='%s' s5='%s'", a2, v3.c_str(), v4.c_str(), v5.c_str());
  std::string uri;
  for (auto *c : {&v3, &v4, &v5}) if (c->rfind("content://", 0) == 0) uri = *c;
  if (uri.empty() || !g_import_pending.exchange(false)) return;
  if (copy_content_uri_to_music(e, g_overlay_activity, uri)) {
    scan_local_music();
    flog("import: done, tracks=%zu", g_local_tracks.size());
  }
}

void install_doc_hook() {
  void *addr = dlsym(RTLD_DEFAULT, "Java_org_levimc_launcher_preloader_PreloaderInput_nativeOnDocumentResult");
  if (!addr) { flog("doc: symbol not found"); return; }
  const int rc = pl::memory::hook(addr, (void *)&import_picker_detour, (void **)&g_doc_result_orig, pl::memory::Normal);
  flog("doc: hook onDocumentResult @%p rc=%d", addr, rc);
}

// 打开系统文件选择器
void open_music_picker(JNIEnv *env) {
  if (!env || !g_overlay_activity) return;
  jclass intentCls = env->FindClass("android/content/Intent");
  jmethodID ctor = intentCls ? env->GetMethodID(intentCls, "<init>", "(Ljava/lang/String;)V") : nullptr;
  jobject intent = ctor ? env->NewObject(intentCls, ctor, env->NewStringUTF("android.intent.action.OPEN_DOCUMENT")) : nullptr;
  if (!intent) { env->ExceptionClear(); return; }
  jmethodID setType = env->GetMethodID(intentCls, "setType", "(Ljava/lang/String;)Landroid/content/Intent;");
  if (setType) env->CallObjectMethod(intent, setType, env->NewStringUTF("*/*"));
  jmethodID addCat = env->GetMethodID(intentCls, "addCategory", "(Ljava/lang/String;)Landroid/content/Intent;");
  if (addCat) env->CallObjectMethod(intent, addCat, env->NewStringUTF("android.intent.category.OPENABLE"));
  jmethodID putExtra = env->GetMethodID(intentCls, "putExtra", "(Ljava/lang/String;Z)Landroid/content/Intent;");
  if (putExtra) env->CallObjectMethod(intent, putExtra, env->NewStringUTF("android.intent.extra.ALLOW_MULTIPLE"), JNI_TRUE);
  g_import_pending.store(true);
  jclass actCls = env->FindClass("android/app/Activity");
  jmethodID start = actCls ? env->GetMethodID(actCls, "startActivityForResult", "(Landroid/content/Intent;I)V") : nullptr;
  if (start) env->CallVoidMethod(g_overlay_activity, start, intent, (jint)7001);
  if (env->ExceptionCheck()) { jni_log_exception(env, "open_music_picker"); }
  flog("import: picker opened");
}

// ===== Activity 生命周期钩子：启动器每次设置 Activity 时重建球（和叶子一样的时机）=====
void (*g_set_activity_orig)(void *, void *, void *) = nullptr;

void overlay_recreate_for(JNIEnv *env, jobject activity);

void set_activity_detour(void *env, void *thiz, void *activity) {
  if (g_set_activity_orig) g_set_activity_orig(env, thiz, activity);
  flog("activity: nativeSetActivity");
  if (!activity) return;
  JNIEnv *e = (JNIEnv *)env;
  overlay_recreate_for(e, (jobject)activity);
}

void install_activity_hook() {
  void *addr = dlsym(RTLD_DEFAULT, "Java_org_levimc_launcher_preloader_PreloaderInput_nativeSetActivity");
  if (!addr) { flog("activity: symbol not found"); return; }
  const int rc = pl::memory::hook(addr, (void *)&set_activity_detour, (void **)&g_set_activity_orig,
                                  pl::memory::Normal);
  flog("activity: hook setActivity @%p rc=%d", addr, rc);
}

void install_preloader_touch_hook() {
  void *addr = dlsym(RTLD_DEFAULT, "Java_org_levimc_launcher_preloader_PreloaderInput_nativeOnTouch");
  if (!addr) { flog("pltouch: symbol not found"); return; }
  const int rc = pl::memory::hook(addr, (void *)&pl_touch_detour, (void **)&g_pl_touch_orig,
                                  pl::memory::Normal);
  flog("pltouch: hook nativeOnTouch @%p rc=%d orig=%p", addr, rc, (void *)g_pl_touch_orig);
}

long on_touch_jni(void *env, void *thiz, long a2, void *motion, int a4, int a5, int a6, int a7,
              int a8, long a9, long a10, int a11, int a12, int a13, int a14, int a15,
              int a16, int a17, float a18, float a19) {
  static std::atomic<int> logged{0};
  load_amotion();
  int action = -1;
  float x = 0, y = 0;
  int pointers = 1;
  if (p_get_action && p_get_x && p_get_y && motion) {
    action = p_get_action(env, motion);
    x = p_get_x(env, motion, 0);
    y = p_get_y(env, motion, 0);
    if (p_get_count) pointers = p_get_count(env, motion);
  }
  const int n = logged.fetch_add(1) + 1;
  if (n <= 12) {
    flog("touch #%d raw: x0=%p x1=%p x2=%ld x3=%p a4=%d a5=%d a6=%d a7=%d a8=%d a9=%ld a10=%ld "
         "a11=%d a12=%d a13=%d a14=%d a15=%d a16=%d a17=%d f18=%.2f f19=%.2f | am action=%d x=%.1f y=%.1f ptr=%d",
         n, env, thiz, a2, motion, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15, a16, a17,
         a18, a19, action, x, y, pointers);
  }
  bool consumed = false;
  if (action >= 0 && pointers <= 1) {
    float cx = g_ball_x.load();
    float cy = g_ball_y.load();
    const bool auto_pos = (cx < 0 || cy < 0);
    if (!auto_pos) {
      if ((action & 0xff) == 0) refresh_ball_offset((JNIEnv *)env);
      const float box = g_ball_off_x.load(), boy = g_ball_off_y.load();
      const float sxc = cx + box, syc = cy + boy;   // 球在屏幕上的中心
      const int masked = action & 0xff;
      const float dx = x - sxc, dy = y - syc;
      const float dist2 = dx * dx + dy * dy;
      if (masked == 0 /*DOWN*/) {
        if (dist2 <= (g_ball_r + 28) * (g_ball_r + 28)) {
          g_ball_drag.store(true);
          g_ball_grab_dx = dx;
          g_ball_grab_dy = dy;
          g_ball_down_x = x;
          g_ball_down_y = y;
          consumed = true;
          flog("touch: ball DOWN grab=(%.0f,%.0f)", dx, dy);
        }
      } else if (masked == 2 /*MOVE*/) {
        if (g_ball_drag.load()) {
          {
            const float half = g_overlay_w * 0.5f;
            float sx = x - g_ball_grab_dx, sy = y - g_ball_grab_dy;
            const float pw2 = (float)g_phys_w.load(), ph2 = (float)g_phys_h.load();
            if (pw2 > 0) sx = std::fmax(half, std::fmin(pw2 - half, sx));
            if (ph2 > 0) sy = std::fmax(half, std::fmin(ph2 - half, sy));
            g_ball_x.store(sx - box);
            g_ball_y.store(sy - boy);
          }
          consumed = true;
        }
      } else if (masked == 1 /*UP*/) {
        if (g_ball_drag.load()) {
          g_ball_drag.store(false);
          const float mvx = x - g_ball_down_x, mvy = y - g_ball_down_y;
          if (mvx * mvx + mvy * mvy < 16 * 16) {
            flog("touch: ball CLICK -> toggle menu");
            toggle_menu();
          }
          consumed = true;
        }
      } else if (masked == 3 /*CANCEL*/) {
        g_ball_drag.store(false);
      }
    }
  }
  long ret = 0;
  if (!consumed) {
    if (g_touch_orig)
      ret = g_touch_orig(env, thiz, a2, motion, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13,
                         a14, a15, a16, a17, a18, a19);
  } else {
    ret = 1;
  }
  return ret;
}

// Router::_pushRoute hook（66.1 @ 0x9f9164c）
long on_push_route(void *router, void *str, int mode, void *a3, void *a4, void *a5, void *a6, void *a7) {
  if (!g_push_orig) return 0;
  const uintptr_t r = (uintptr_t)router & 0x00FFFFFFFFFFFFFFULL;
  if (r && !g_router_for_push) {
    g_router_for_push = (void *)r;
    flog("pushRoute: router captured @0x%llx", (unsigned long long)r);
  }
  std::string route = read_alt_string(str);
  if (!route.empty() && route.find("/dango/menu") == std::string::npos) {
    std::lock_guard<std::mutex> lk(g_last_route_mu);
    g_last_route = route;
  }
  flog("pushRoute: '%s' mode=%d", route.c_str(), mode);
  (void)a3; (void)a4; (void)a5; (void)a6; (void)a7;
  return g_push_orig(router, str, mode);
}

long on_resource_request(void *self, const void *request, void *response) {
  static std::atomic<int> calls{0};
  const int n = calls.fetch_add(1) + 1;
  const std::string url = read_alt_string(request);  // absoluteUrl @ +0
  if (n <= 12) flog("oreui req #%d url='%s'", n, url.c_str());
  const int rc = serve_ours(url, response);
  if (rc >= 0) {
    flog("oreui req #%d served rc=%d", n, rc);
    return rc;
  }
  if (!g_orig_onrequest) return 1;
  return g_orig_onrequest(self, request, response);
}

// ---- 通用安全 hook：保存全部参数寄存器（含 sret x8 与 q0-q7）-------------
extern "C" void *g_hook_orig[64] = {};

extern "C" void probe_hook_handler(void *regs, int slot);

#define PROBE_STUB(N)                                                        \
  __attribute__((naked)) void probe_stub_##N() {                             \
    __asm__ volatile(                                                         \
        "sub sp, sp, #0x200\n"                                                \
        "stp x0, x1, [sp, #0]\n"                                              \
        "stp x2, x3, [sp, #16]\n"                                             \
        "stp x4, x5, [sp, #32]\n"                                             \
        "stp x6, x7, [sp, #48]\n"                                             \
        "str x8, [sp, #64]\n"                                                 \
        "stp q0, q1, [sp, #80]\n"                                             \
        "stp q2, q3, [sp, #112]\n"                                            \
        "stp q4, q5, [sp, #144]\n"                                            \
        "stp q6, q7, [sp, #176]\n"                                            \
        "str x30, [sp, #208]\n"                                               \
        "mov x0, sp\n"                                                        \
        "mov w1, #" #N "\n"                                                   \
        "bl probe_hook_handler\n"                                             \
        "ldr x30, [sp, #208]\n"                                               \
        "ldp q0, q1, [sp, #80]\n"                                             \
        "ldp q2, q3, [sp, #112]\n"                                            \
        "ldp q4, q5, [sp, #144]\n"                                            \
        "ldp q6, q7, [sp, #176]\n"                                            \
        "ldr x8, [sp, #64]\n"                                                 \
        "ldp x6, x7, [sp, #48]\n"                                             \
        "ldp x4, x5, [sp, #32]\n"                                             \
        "ldp x2, x3, [sp, #16]\n"                                             \
        "ldp x0, x1, [sp, #0]\n"                                              \
        "add sp, sp, #0x200\n"                                                \
        "adrp x16, g_hook_orig\n"                                             \
        "add x16, x16, :lo12:g_hook_orig\n"                                   \
        "ldr x16, [x16, #(8 * " #N ")]\n"                                     \
        "br x16\n");                                                          \
  }

PROBE_STUB(0)
PROBE_STUB(1)
PROBE_STUB(2)
PROBE_STUB(3)
PROBE_STUB(4)
PROBE_STUB(5)
PROBE_STUB(6)
PROBE_STUB(7)
PROBE_STUB(8)
PROBE_STUB(9)

// 安全读取：判断地址是否在映射内
struct MapRange { uintptr_t start, end; };
MapRange find_range(uintptr_t addr) {
  MapRange r{0, 0};
  if (FILE *m = fopen("/proc/self/maps", "r")) {
    char line[512];
    while (fgets(line, sizeof(line), m)) {
      unsigned long s = 0, e = 0;
      if (sscanf(line, "%lx-%lx", &s, &e) != 2) continue;
      if (s <= addr && addr < e) { r.start = s; r.end = e; break; }
    }
    fclose(m);
  }
  return r;
}

bool printable_span(const unsigned char *p, size_t n) {
  size_t good = 0;
  for (size_t i = 0; i < n; ++i) {
    unsigned char c = p[i];
    if (c == 0) break;
    if (c >= 0x20 && c < 0x7f) good++;
    else if (c >= 0x80) good++;  // 粗略允许 UTF-8
    else return false;
  }
  return good >= 3;
}

// 尝试把指针当作 std::string 或 C 字符串读出来
void try_string(uintptr_t p, char *out, size_t cap) {
  out[0] = 0;
  if (!p) return;
  MapRange r = find_range(p);
  if (!r.start) return;
  size_t avail = r.end - p;
  if (avail < 8) return;
  auto *b = (const unsigned char *)p;
  // C 字符串
  size_t n = 0;
  while (n < avail && n < cap - 1 && b[n]) { out[n] = (char)b[n]; ++n; }
  out[n] = 0;
  if (n >= 3 && printable_span(b, n)) return;
  // std::string：短串 size 在 byte0（两种布局都试）
  for (int mode = 0; mode < 2; ++mode) {
    unsigned char sz = b[0];
    size_t len = (mode == 0) ? (sz >> 1) : sz;
    if (len >= 3 && len < 200 && (size_t)(1 + len) < avail) {
      if (printable_span(b + 1, len)) {
        std::memcpy(out, b + 1, len);
        out[len] = 0;
        return;
      }
    }
  }
  out[0] = 0;
}

std::atomic<int> g_probe_calls[4];

extern "C" void probe_hook_handler(void *regs, int slot) {
  if (slot < 0 || slot > 3) return;
  uintptr_t *r = (uintptr_t *)regs;
  int n = g_probe_calls[slot].fetch_add(1) + 1;
  if (n > 12 && n % 200 != 0) return;
  char s1[256], s2[256];
  try_string(r[1], s1, sizeof(s1));
  try_string(r[2], s2, sizeof(s2));
  flog("oreui[slot%d] #%d this=0x%llx a1=0x%llx '%s' a2=0x%llx '%s'", slot, n,
       (unsigned long long)r[0], (unsigned long long)r[1], s1,
       (unsigned long long)r[2], s2);
}

bool install_probe_hook(int idx, void *target) {
  void *stub = nullptr;
  switch (idx) {
    case 0: stub = (void *)&probe_stub_0; break;
    case 1: stub = (void *)&probe_stub_1; break;
    case 2: stub = (void *)&probe_stub_2; break;
    case 3: stub = (void *)&probe_stub_3; break;
    default: return false;
  }
  const int rc = pl::memory::hook(target, stub, (void **)&g_hook_orig[idx], pl::memory::Normal);
  flog("oreui hook idx=%d target=0x%llx rc=%d orig=%p", idx, (unsigned long long)(uintptr_t)target, rc,
       g_hook_orig[idx]);
  return rc == 0;
}

// ---- 音频：JNI MediaPlayer -------------------------------------------------
JavaVM *g_vm = nullptr;

// ---- 原生悬浮球：JNI 在启动器 Activity decorView 上叠加 ImageView -------------
std::atomic<bool> g_overlay_ready{false};
std::atomic<bool> g_overlay_moving{false};
jobject g_overlay_view = nullptr;   // 全局引用
jobject g_overlay_wm = nullptr;
jobject g_overlay_wmp = nullptr;
jobject g_overlay_container = nullptr;
static jmethodID g_m_updView = nullptr;   // WindowManager.updateViewLayout
static jfieldID g_f_lpX = nullptr, g_f_lpY = nullptr;
bool g_overlay_use_wm = false;
bool g_overlay_system = false;   // true = TYPE_APPLICATION_OVERLAY 系统悬浮窗（不依赖 Activity，常驻）
jobject g_overlay_parent = nullptr; // decorView 全局引用
jobject g_overlay_activity = nullptr;
jfloat g_overlay_w = 144.0f * (float)g_ball_scale.load() / 100.0f;

void overlay_move(float x, float y) {
  if (!g_overlay_use_wm || !g_overlay_view || !g_overlay_wm || !g_overlay_wmp || !g_m_updView) return;
  if (!g_f_lpX || !g_f_lpY) return;
  JNIEnv *env = ui_env();
  if (!env) return;
  env->SetIntField(g_overlay_wmp, g_f_lpX, (jint)(x - g_overlay_w * 0.5f));
  env->SetIntField(g_overlay_wmp, g_f_lpY, (jint)(y - g_overlay_w * 0.5f));
  env->CallVoidMethod(g_overlay_wm, g_m_updView, g_overlay_view, g_overlay_wmp);
  if (env->ExceptionCheck()) env->ExceptionClear();
}

std::atomic<bool> g_overlay_tried{false};

jobject overlay_current_decor(JNIEnv *env) {
  if (!g_overlay_activity) return nullptr;
  jclass actCls = env->FindClass("android/app/Activity");
  jmethodID gw = env->GetMethodID(actCls, "getWindow", "()Landroid/view/Window;");
  jobject win = gw ? env->CallObjectMethod(g_overlay_activity, gw) : nullptr;
  if (!win) { if (env->ExceptionCheck()) env->ExceptionClear(); return nullptr; }
  jclass winCls = env->FindClass("android/view/Window");
  jmethodID gdv = env->GetMethodID(winCls, "getDecorView", "()Landroid/view/View;");
  jobject decor = gdv ? env->CallObjectMethod(win, gdv) : nullptr;
  if (env->ExceptionCheck()) env->ExceptionClear();
  return decor;
}

void overlay_refresh(JNIEnv *env) {
  if (g_overlay_use_wm) return;   // 独立窗口图层无需重挂
  if (!g_overlay_view || !env) return;
  jclass vc = env->FindClass("android/view/View");
  jmethodID att = vc ? env->GetMethodID(vc, "isAttachedToWindow", "()Z") : nullptr;
  bool isAtt = att ? (env->CallBooleanMethod(g_overlay_view, att) == JNI_TRUE) : false;
  if (env->ExceptionCheck()) env->ExceptionClear();
  if (isAtt) {
    // 已挂载：只把它移到最上层，不重挂（重挂会让它掉到游戏层下面）
    jclass vg = env->FindClass("android/view/ViewGroup");
    jmethodID gp = vc ? env->GetMethodID(vc, "getParent", "()Landroid/view/ViewParent;") : nullptr;
    jobject parent = gp ? env->CallObjectMethod(g_overlay_view, gp) : nullptr;
    jmethodID bcf = vg ? env->GetMethodID(vg, "bringChildToFront", "(Landroid/view/View;)V") : nullptr;
    if (bcf && parent) { env->CallVoidMethod(parent, bcf, g_overlay_view); if (env->ExceptionCheck()) env->ExceptionClear(); }
    return;
  }
  // 未挂载：重新添加到当前 decor
  jobject decor = overlay_current_decor(env);
  if (!decor) return;
  jclass vg = env->FindClass("android/view/ViewGroup");
  jmethodID add = vg ? env->GetMethodID(vg, "addView",
      "(Landroid/view/View;Landroid/view/ViewGroup$LayoutParams;)V") : nullptr;
  jclass lpCls = env->FindClass("android/widget/FrameLayout$LayoutParams");
  jmethodID lpCtor = lpCls ? env->GetMethodID(lpCls, "<init>", "(II)V") : nullptr;
  jobject lp = lpCtor ? env->NewObject(lpCls, lpCtor, (jint)g_overlay_w, (jint)g_overlay_w) : nullptr;
  if (add && lp) {
    env->CallVoidMethod(decor, add, g_overlay_view, lp);
    if (env->ExceptionCheck()) env->ExceptionClear();
    else flog("overlay: re-attached by refresh");
  }
}

void overlay_ensure(JNIEnv *env) {
  if (!g_overlay_view || !g_overlay_parent || !env) return;
  jclass vcls = env->FindClass("android/view/View");
  jmethodID att = env->GetMethodID(vcls, "isAttachedToWindow", "()Z");
  bool isAtt = att ? (env->CallBooleanMethod(g_overlay_view, att) == JNI_TRUE) : false;
  if (env->ExceptionCheck()) { env->ExceptionClear(); return; }
  if (isAtt) return;
  jclass vgCls = env->FindClass("android/view/ViewGroup");
  jmethodID add = env->GetMethodID(vgCls, "addView",
                                  "(Landroid/view/View;Landroid/view/ViewGroup$LayoutParams;)V");
  jclass lpCls = env->FindClass("android/widget/FrameLayout$LayoutParams");
  jmethodID lpCtor = env->GetMethodID(lpCls, "<init>", "(II)V");
  jobject lp = lpCtor ? env->NewObject(lpCls, lpCtor, (jint)g_overlay_w, (jint)g_overlay_w) : nullptr;
  if (add && lp) {
    env->CallVoidMethod(g_overlay_parent, add, g_overlay_view, lp);
    if (env->ExceptionCheck()) env->ExceptionClear();
    else flog("overlay: re-attached to decorView");
  }
  // 重新定位
  overlay_move(g_ball_x.load() > 0 ? g_ball_x.load() : 2400.0f,
               g_ball_y.load() > 0 ? g_ball_y.load() : 550.0f);
}

// 选择一个 decorView 已附着窗口的 Activity（mActivities 里第一个不一定是当前前台）
jobject find_live_activity(JNIEnv *env) {
  jclass atCls = env->FindClass("android/app/ActivityThread");
  jmethodID cur = atCls ? env->GetStaticMethodID(atCls, "currentActivityThread", "()Landroid/app/ActivityThread;") : nullptr;
  jobject at = cur ? env->CallStaticObjectMethod(atCls, cur) : nullptr;
  if (!at) { env->ExceptionClear(); return nullptr; }
  jfieldID actsF = env->GetFieldID(atCls, "mActivities", "Landroid/util/ArrayMap;");
  jobject map = actsF ? env->GetObjectField(at, actsF) : nullptr;
  if (!map) { env->ExceptionClear(); return nullptr; }
  jclass mapCls = env->FindClass("android/util/ArrayMap");
  jmethodID sizeM = env->GetMethodID(mapCls, "size", "()I");
  jmethodID valM = env->GetMethodID(mapCls, "valueAt", "(I)Ljava/lang/Object;");
  jclass recCls = env->FindClass("android/app/ActivityThread$ActivityClientRecord");
  jfieldID actF = recCls ? env->GetFieldID(recCls, "activity", "Landroid/app/Activity;") : nullptr;
  jclass actCls2 = env->FindClass("android/app/Activity");
  jmethodID gw = env->GetMethodID(actCls2, "getWindow", "()Landroid/view/Window;");
  jclass winCls = env->FindClass("android/view/Window");
  jmethodID gdv = env->GetMethodID(winCls, "getDecorView", "()Landroid/view/View;");
  jclass vCls = env->FindClass("android/view/View");
  jmethodID att = env->GetMethodID(vCls, "isAttachedToWindow", "()Z");
  jint n = sizeM ? env->CallIntMethod(map, sizeM) : 0;
  for (jint i = 0; i < n; ++i) {
    jobject rec = valM ? env->CallObjectMethod(map, valM, i) : nullptr;
    if (!rec) continue;
    jobject a = actF ? env->GetObjectField(rec, actF) : nullptr;
    if (!a) continue;
    jobject win = gw ? env->CallObjectMethod(a, gw) : nullptr;
    jobject decor = (win && gdv) ? env->CallObjectMethod(win, gdv) : nullptr;
    bool ok = (decor && att) ? (env->CallBooleanMethod(decor, att) == JNI_TRUE) : false;
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (ok) {
      flog("overlay: picked live activity idx=%d", (int)i);
      return env->NewGlobalRef(a);
    }
  }
  return nullptr;
}

// 小米/红米/HyperOS：系统悬浮窗（TYPE_APPLICATION_OVERLAY）addView 能成功但会被系统隐藏（球看不到），
// 直接改用挂在 Activity 上的 fallback 窗口。也支持在 data 目录放 prefer_fallback_overlay 文件强制走 fallback。
static bool prefer_fallback_overlay() {
  const std::string marker = g_data_dir + "/prefer_fallback_overlay";
  if (access(marker.c_str(), F_OK) == 0) return true;
  char v[PROP_VALUE_MAX] = {0};
  if (__system_property_get("ro.miui.ui.version.name", v) > 0) return true;
  if (__system_property_get("ro.mi.os.version.name", v) > 0) return true;
  return false;
}

void overlay_create(JNIEnv *env) {
  static std::mutex s_create_mu;
  std::lock_guard<std::mutex> lk(s_create_mu);
  if (g_overlay_view || !env) return;
  JNIEnv *e = env;
  auto fail = [&](const char *why) { flog("overlay: fail %s", why); if (e->ExceptionCheck()) e->ExceptionClear(); };
  jobject activity = g_overlay_activity;
  // 校验 Activity 是否仍有效（进入世界/回主界面会重建 Activity）
  if (activity) {
    jclass actCls = e->FindClass("android/app/Activity");
    jmethodID gw = actCls ? e->GetMethodID(actCls, "getWindow", "()Landroid/view/Window;") : nullptr;
    jobject win = gw ? e->CallObjectMethod(activity, gw) : nullptr;
    jclass winCls = e->FindClass("android/view/Window");
    jmethodID gdv = winCls ? e->GetMethodID(winCls, "getDecorView", "()Landroid/view/View;") : nullptr;
    jobject decor0 = gdv ? e->CallObjectMethod(win, gdv) : nullptr;
    jclass vCls0 = e->FindClass("android/view/View");
    jmethodID att0 = vCls0 ? e->GetMethodID(vCls0, "isAttachedToWindow", "()Z") : nullptr;
    bool ok0 = (decor0 && att0) ? (e->CallBooleanMethod(decor0, att0) == JNI_TRUE) : false;
    if (e->ExceptionCheck()) e->ExceptionClear();
    if (!ok0) {
      // 可能是刚 setActivity 还没附着：先保留，尝试用它创建（失败再交给触摸重试）
      flog("overlay: activity not attached yet (keep)");
    }
  }
  if (!activity) {
    activity = find_live_activity(e);
    if (activity) { g_overlay_activity = activity; }
  }
  if (!activity) {
    jclass atCls = e->FindClass("android/app/ActivityThread");
    jmethodID cur = atCls ? e->GetStaticMethodID(atCls, "currentActivityThread", "()Landroid/app/ActivityThread;") : nullptr;
    jobject at = cur ? e->CallStaticObjectMethod(atCls, cur) : nullptr;
    jfieldID actsF = atCls ? e->GetFieldID(atCls, "mActivities", "Landroid/util/ArrayMap;") : nullptr;
    jobject map = actsF ? e->GetObjectField(at, actsF) : nullptr;
    jclass mapCls = e->FindClass("android/util/ArrayMap");
    jmethodID sizeM = mapCls ? e->GetMethodID(mapCls, "size", "()I") : nullptr;
    jmethodID valM = mapCls ? e->GetMethodID(mapCls, "valueAt", "(I)Ljava/lang/Object;") : nullptr;
    jclass recCls = e->FindClass("android/app/ActivityThread$ActivityClientRecord");
    jfieldID actF = recCls ? e->GetFieldID(recCls, "activity", "Landroid/app/Activity;") : nullptr;
    jint n = sizeM ? e->CallIntMethod(map, sizeM) : 0;
    for (jint k = 0; k < n && !activity; ++k) {
      jobject rec = valM ? e->CallObjectMethod(map, valM, k) : nullptr;
      if (!rec) continue;
      activity = actF ? e->GetObjectField(rec, actF) : nullptr;
    }
    if (!activity) return fail("activity");
    g_overlay_activity = e->NewGlobalRef(activity);
  }
  jclass bf = e->FindClass("android/graphics/BitmapFactory");
  jmethodID dec = bf ? e->GetStaticMethodID(bf, "decodeFile", "(Ljava/lang/String;)Landroid/graphics/Bitmap;") : nullptr;
  std::string png = g_data_dir + "/ball.png";
  jobject bmp = dec ? e->CallStaticObjectMethod(bf, dec, e->NewStringUTF(png.c_str())) : nullptr;
  if (!bmp) return fail("decodeFile");
  jclass ivCls = e->FindClass("android/widget/ImageView");
  jmethodID ivCtor = ivCls ? e->GetMethodID(ivCls, "<init>", "(Landroid/content/Context;)V") : nullptr;
  jobject iv = ivCtor ? e->NewObject(ivCls, ivCtor, activity) : nullptr;
  if (!iv) return fail("new ImageView");
  jmethodID setBmp = e->GetMethodID(ivCls, "setImageBitmap", "(Landroid/graphics/Bitmap;)V");
  if (setBmp) e->CallVoidMethod(iv, setBmp, bmp);
  if (g_phys_w.load() <= 0) query_display_size(e);
  const float pw = (float)(g_phys_w.load() > 0 ? g_phys_w.load() : 2400);
  const float ph = (float)(g_phys_h.load() > 0 ? g_phys_h.load() : 1200);
  float bx = g_ball_x.load(), by = g_ball_y.load();
  if (bx < 0 || by < 0) { bx = pw * 0.06f; by = ph * 0.10f; g_ball_x.store(bx); g_ball_y.store(by); }   // 默认左上角
  // 优先：系统级悬浮窗（TYPE_APPLICATION_OVERLAY=2038，不需要 Activity token，进出世界不消失）
  // 小米/红米/HyperOS 上系统悬浮窗会被隐藏，直接走 Activity 附着的 fallback 窗口
  const bool use_sys_overlay = !prefer_fallback_overlay();
  if (!use_sys_overlay) flog("overlay: MIUI/HyperOS detected -> fallback window");
  if (use_sys_overlay) {
    jclass wmpClsS = e->FindClass("android/view/WindowManager$LayoutParams");
    jmethodID wmpCtorS = wmpClsS ? e->GetMethodID(wmpClsS, "<init>", "(IIIII)V") : nullptr;
    jobject wmpS = wmpCtorS ? e->NewObject(wmpClsS, wmpCtorS, (jint)g_overlay_w, (jint)g_overlay_w,
                                             2038, 8 | 16 | 0x200, -3) : nullptr;
    jclass ctxClsS = e->FindClass("android/content/Context");
    jmethodID gssS = ctxClsS ? e->GetMethodID(ctxClsS, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;") : nullptr;
    jobject wmS = gssS ? e->CallObjectMethod(activity, gssS, e->NewStringUTF("window")) : nullptr;
    jclass wmClsS = e->FindClass("android/view/WindowManager");
    jmethodID addS = wmClsS ? e->GetMethodID(wmClsS, "addView", "(Landroid/view/View;Landroid/view/ViewGroup$LayoutParams;)V") : nullptr;
    if (wmpS && wmS && addS) {
      jclass vc0 = e->FindClass("android/view/View");
      jfieldID fgS = e->GetFieldID(wmpClsS, "gravity", "I");
      jfieldID fxS = e->GetFieldID(wmpClsS, "x", "I");
      jfieldID fyS = e->GetFieldID(wmpClsS, "y", "I");
      if (fgS) e->SetIntField(wmpS, fgS, 48 | 3);
      if (fxS) e->SetIntField(wmpS, fxS, (jint)(bx - g_overlay_w * 0.5f));
      if (fyS) e->SetIntField(wmpS, fyS, (jint)(by - g_overlay_w * 0.5f));
      e->CallVoidMethod(wmS, addS, iv, wmpS);
      if (!e->ExceptionCheck()) {
        g_overlay_view = e->NewGlobalRef(iv);
        g_overlay_wm = e->NewGlobalRef(wmS);
        g_overlay_wmp = e->NewGlobalRef(wmpS);
        g_overlay_use_wm = true;
        g_overlay_system = true;
        g_overlay_ready.store(true);
        g_f_lpX = fxS; g_f_lpY = fyS;
        g_m_updView = wmClsS ? e->GetMethodID(wmClsS, "updateViewLayout", "(Landroid/view/View;Landroid/view/ViewGroup$LayoutParams;)V") : nullptr;
        flog("overlay: SYSTEM overlay ball added @(%.0f,%.0f)", bx, by);
        return;
      }
      e->ExceptionClear();
      flog("overlay: system overlay denied, fallback panel");
    }
  }
  // 小窗口（144x144），拖动时只 updateViewLayout
  jclass wmpCls = e->FindClass("android/view/WindowManager$LayoutParams");
  jmethodID wmpCtor = wmpCls ? e->GetMethodID(wmpCls, "<init>", "(IIIII)V") : nullptr;
  jobject wmp = wmpCtor ? e->NewObject(wmpCls, wmpCtor, (jint)g_overlay_w, (jint)g_overlay_w,
                                        1000, 8 | 16 | 0x100 | 0x200, -3) : nullptr;
  if (!wmp) return fail("wmp");
  jclass vCls = e->FindClass("android/view/View");
  jfieldID fg = e->GetFieldID(wmpCls, "gravity", "I");
  jfieldID fx = e->GetFieldID(wmpCls, "x", "I");
  jfieldID fy = e->GetFieldID(wmpCls, "y", "I");
  jfieldID ftok = e->GetFieldID(wmpCls, "token", "Landroid/os/IBinder;");
  if (fg) e->SetIntField(wmp, fg, 48 | 3);
  if (fx) e->SetIntField(wmp, fx, (jint)(bx - g_overlay_w * 0.5f));
  if (fy) e->SetIntField(wmp, fy, (jint)(by - g_overlay_w * 0.5f));
  if (ftok) {
    jclass actCls = e->FindClass("android/app/Activity");
    jmethodID gw = e->GetMethodID(actCls, "getWindow", "()Landroid/view/Window;");
    jobject win = gw ? e->CallObjectMethod(activity, gw) : nullptr;
    jclass winCls = e->FindClass("android/view/Window");
    jmethodID gdv = e->GetMethodID(winCls, "getDecorView", "()Landroid/view/View;");
    jobject decor = gdv ? e->CallObjectMethod(win, gdv) : nullptr;
    jmethodID gwt = vCls ? e->GetMethodID(vCls, "getWindowToken", "()Landroid/os/IBinder;") : nullptr;
    jobject tok = (decor && gwt) ? e->CallObjectMethod(decor, gwt) : nullptr;
    if (tok) e->SetObjectField(wmp, ftok, tok);
  }
  jclass ctxCls = e->FindClass("android/content/Context");
  jmethodID gss = ctxCls ? e->GetMethodID(ctxCls, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;") : nullptr;
  jobject wm = gss ? e->CallObjectMethod(activity, gss, e->NewStringUTF("window")) : nullptr;
  jclass wmCls = e->FindClass("android/view/WindowManager");
  jclass vgCls = e->FindClass("android/view/ViewGroup");
  jmethodID addWm = wmCls ? e->GetMethodID(wmCls, "addView", "(Landroid/view/View;Landroid/view/ViewGroup$LayoutParams;)V") : nullptr;
  if (!wm || !addWm) return fail("wm");
  e->CallVoidMethod(wm, addWm, iv, wmp);
  if (e->ExceptionCheck()) { jni_log_exception(e, "ball WM addView"); return fail("WM.addView"); }
  // 缓存拖动所需 ID（避免每帧查类）
  g_f_lpX = fx; g_f_lpY = fy;
  g_m_updView = wmCls ? e->GetMethodID(wmCls, "updateViewLayout", "(Landroid/view/View;Landroid/view/ViewGroup$LayoutParams;)V") : nullptr;
  g_overlay_view = e->NewGlobalRef(iv);
  
  g_overlay_wm = e->NewGlobalRef(wm);
  g_overlay_wmp = e->NewGlobalRef(wmp);
  g_overlay_use_wm = true;
  g_overlay_ready.store(true);
  flog("overlay: ball WM window added @(%.0f,%.0f) size=%.0f", bx, by, (double)g_overlay_w);
}

// 用新的 Activity 重建球窗口（叶子同款生命周期时机）
void overlay_recreate_for(JNIEnv *env, jobject activity) {
  if (!env || !activity) return;
  if (g_overlay_wm && g_overlay_view) {
    jclass wmCls = env->FindClass("android/view/WindowManager");
    jmethodID rm = wmCls ? env->GetMethodID(wmCls, "removeView", "(Landroid/view/View;)V") : nullptr;
    if (rm) env->CallVoidMethod(g_overlay_wm, rm, g_overlay_view);
    if (env->ExceptionCheck()) { env->ExceptionClear(); flog("overlay: removeView failed on recreate"); }
  }
  g_overlay_view = nullptr; g_overlay_wm = nullptr; g_overlay_wmp = nullptr;
  g_overlay_container = nullptr;
  g_overlay_use_wm = false;
  g_overlay_system = false;
  g_overlay_ready.store(false);
  g_overlay_activity = env->NewGlobalRef(activity);
  g_overlay_ready.store(false);   // 等下一次触摸（此时 Activity 已附着）再重建
  flog("activity: ball pending recreate");
}

void overlay_resize(JNIEnv *env) {
  if (!env) return;
  if (g_overlay_wm && g_overlay_view) {
    jclass wmCls = env->FindClass("android/view/WindowManager");
    jmethodID rm = wmCls ? env->GetMethodID(wmCls, "removeView", "(Landroid/view/View;)V") : nullptr;
    if (rm) env->CallVoidMethod(g_overlay_wm, rm, g_overlay_view);
    if (env->ExceptionCheck()) env->ExceptionClear();
  }
  g_overlay_view = nullptr; g_overlay_wm = nullptr; g_overlay_wmp = nullptr;
  g_overlay_container = nullptr;
  g_overlay_use_wm = false; g_overlay_system = false;
  g_overlay_ready.store(false);
  overlay_create(env);
  flog("overlay: resized to %.0f", (double)g_overlay_w);
}

std::atomic<int> g_pos_ms{-1};
std::atomic<long long> g_pos_sample_mono{-1};   // g_pos_ms 采样时的 steady_clock 毫秒
std::atomic<int> g_dur_ms{0};
std::atomic<bool> g_audio_started{false};
std::atomic<bool> g_audio_finished{false};   // 一首歌自然播完
std::atomic<bool> g_world_ready{false};
std::atomic<int> g_audio_cmd{0};      // 1 = pause, 2 = resume
std::atomic<bool> g_paused{false};
std::string g_font_id;      // 空字符串 = 默认字体
std::atomic<bool> g_lyrics_on{true};
std::atomic<int> g_lyric_style{0};   // 0经典 1波浪 2呼吸 3弹跳 4扫光
std::atomic<int> g_lyric_theme{0};   // 0青 1粉紫 2橙金 3青绿 4纯白 5彩虹
std::atomic<bool> g_show_trans{true};
std::atomic<bool> g_show_spectrum{false};   // 频谱功能已移除
std::atomic<bool> g_show_player{false};  // 歌卡已删除
std::atomic<bool> g_show_cockpit{false};   // 驾驶舱歌词（屏幕侧边 2D）默认关
std::atomic<int> g_cockpit_scale{100};     // 驾驶舱歌词字号百分比
std::atomic<bool> g_cockpit_left{false};   // 驾驶舱歌词位置：false=右侧 true=左侧
std::atomic<bool> g_wrap_enabled{false};   // 长句自动换行
std::atomic<int> g_lyric_spacing{1};       // 0紧凑 1标准 2宽松
std::atomic<int> g_lyric_linger{1};        // 0短 1标准 2长（停留/淡出）
std::atomic<int> g_play_mode{0};           // 0列表循环 1单曲循环 2随机播放
std::atomic<int> g_lyric_pos{1};           // 0近 1标准 2远
std::atomic<int> g_pace_ms{380};   // 每首歌估算的“每字演唱时长”
std::atomic<int> g_lyric_sync_ms{0};       // 歌词同步偏移（毫秒，±0.1s 步进）
std::mutex g_sync_mu;
std::map<std::string,int> g_sync_map;      // 每首歌记住自己的偏移
std::string g_cur_song_key;
void sync_load();
void sync_save();
void sync_set_song(const std::string &key);
std::atomic<bool> g_glow_strong{false};    // 加强辉光（近似 bloom）
std::mutex g_cover_mu;
std::vector<unsigned char> g_cover_png;
std::atomic<long long> g_cover_id{0};
std::atomic<bool> g_cover_busy{false};
std::atomic<long long> g_cover_pending{0};
void request_cover(long long song_id);
std::atomic<bool> g_lyric_reset{false};    // 请求清空当前歌词
std::atomic<int> g_song_serial{0};         // 每切换一首歌 +1（用于强制清理残影）
std::atomic<bool> g_lyric_blank{false};    // 无歌词（纯音乐/加载中）
std::atomic<int> g_notice_until{0};
std::mutex g_notice_mu;
std::string g_notice_text;
std::atomic<int> g_eq_preset{0};           // 0关 1低音 2流行 3人声
std::atomic<bool> g_underwater_fx{false};  // 水下音效（闷声）
std::atomic<int> g_stereo_fx{1};           // 立体声增强（Virtualizer）1=开
jobject g_mp_global = nullptr;
jobject g_eq_obj = nullptr;
int g_audio_session = 0;
std::atomic<int> g_lyric_scale{100};   // 歌词字号百分比
std::atomic<int> g_line_lead{260};     // 整句歌词提前出现量(ms)
std::atomic<bool> g_online_lyrics{true};  // 联网歌词查询（可在菜单关闭）
std::atomic<int> g_ball_scale{70};     // 悬浮球大小百分比（默认 70%）
std::mutex g_trans_mu;
std::vector<std::pair<int, std::string>> g_trans_lines;
std::atomic<bool> g_menu_open{false};
std::atomic<bool> g_menu_soft{false};   // 主界面等场景：不切路由，直接在当前页面弹菜单
std::atomic<bool> g_ball_visible{true};
std::atomic<bool> g_in_world{false};
std::atomic<bool> g_restore_req{false};

void restore_last_route() {
  flog("restore: disabled (safe mode)");
}


// 前向声明（这些定义在文件更后面）
extern const char *kSvgBall;
extern const char *kSvgPlay;
extern const char *kSvgPause;
extern const char *kSvgLyrics;
extern const char *kSvgClose;
void on_play_pause(std::string_view, int, float);
void on_toggle_lyrics(std::string_view, int, float);

void register_menu_buttons(bool open);
void register_ball_button();
bool add_icon_button(const char *id, const char *label, const char *svg,
                     void (*cb)(std::string_view, int, float));


// ===== 工具：JNI 异常日志 / UI 线程 JNIEnv =====
static void jni_log_exception(JNIEnv *env, const char *where) {
  if (!env || !env->ExceptionCheck()) return;
  jthrowable thr = env->ExceptionOccurred();
  env->ExceptionClear();
  jclass tc = env->FindClass("java/lang/Throwable");
  jmethodID ts = tc ? env->GetMethodID(tc, "toString", "()Ljava/lang/String;") : nullptr;
  if (ts && thr) {
    jstring js = (jstring)env->CallObjectMethod(thr, ts);
    if (js) {
      const char *c = env->GetStringUTFChars(js, nullptr);
      if (c) { flog("jni exception @%s: %s", where, c); env->ReleaseStringUTFChars(js, c); }
    }
  }
  if (env->ExceptionCheck()) env->ExceptionClear();
}

static JNIEnv *ui_env() {
  if (!g_vm) return nullptr;
  JNIEnv *env = nullptr;
  jint r = g_vm->GetEnv((void **)&env, JNI_VERSION_1_6);
  if (r == JNI_EDETACHED) { if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return nullptr; }
  else if (r != JNI_OK) return nullptr;
  return env;
}

// ================= 叶子式原生悬浮窗菜单 =================
std::atomic<bool> g_nm_on{false};
jobject g_nm_root = nullptr, g_nm_wm = nullptr, g_nm_wmp = nullptr;
int g_nm_pw = 0, g_nm_ph = 0;
int g_nm_card_x = 0, g_nm_card_y = 0, g_nm_card_w = 0, g_nm_card_h = 0;
jobject g_qr_root = nullptr, g_qr_wm = nullptr, g_qr_wmp = nullptr;
int g_nm_page = 0;   // 0播放 1歌词 2网易云 3关于
jobject g_wl_root = nullptr, g_wl_wm = nullptr, g_wl_wmp = nullptr;
std::string g_qr_shown;   // 已显示的二维码内容（避免重复重建）

struct NmBtn { int id; int x, y, w, h; jobject tv; jobject tvGlobal; };
static std::vector<NmBtn> g_nm_btns;
static std::mutex g_nm_mu;
// 播放页进度条（可拖动）
static std::mutex g_pb_mu;
static jobject g_nm_pb = nullptr;
static int g_nm_pb_x = 0, g_nm_pb_y = 0, g_nm_pb_w = 0, g_nm_pb_h = 0;
static jobject nm_pb_create(JNIEnv *env, jobject ctx);
static void nm_pb_clear(JNIEnv *env);
static void nm_pb_set_progress(int v);
static void nm_pb_touch(JNIEnv *env, float x, bool commit);
static bool nm_pb_hit(float x, float y);
static void nm_progress_tick();

static jobject nm_text(JNIEnv *env, jobject ctx, const char *s, float sizePx, jint color) {
  jclass tv = env->FindClass("android/widget/TextView");
  if (!tv) { env->ExceptionClear(); return nullptr; }
  jmethodID ctor = env->GetMethodID(tv, "<init>", "(Landroid/content/Context;)V");
  jobject o = ctor ? env->NewObject(tv, ctor, ctx) : nullptr;
  if (!o) { env->ExceptionClear(); env->DeleteLocalRef(tv); return nullptr; }
  jmethodID setT = env->GetMethodID(tv, "setText", "(Ljava/lang/CharSequence;)V");
  if (setT) {
    jstring js = env->NewStringUTF(s ? s : "");
    if (js) {
      env->CallVoidMethod(o, setT, js);
      env->DeleteLocalRef(js);
    }
  }
  env->CallVoidMethod(o, env->GetMethodID(tv, "setTextSize", "(IF)V"), (jint)0 /*COMPLEX_UNIT_PX*/, sizePx);
  {
    jmethodID ifp = env->GetMethodID(tv, "setIncludeFontPadding", "(Z)V");
    if (ifp) env->CallVoidMethod(o, ifp, JNI_FALSE);
  }
  env->CallVoidMethod(o, env->GetMethodID(tv, "setTextColor", "(I)V"), color);
  env->CallVoidMethod(o, env->GetMethodID(tv, "setGravity", "(I)V"), 17);
  if (env->ExceptionCheck()) env->ExceptionClear();
  env->DeleteLocalRef(tv);
  return o;
}

static void nm_add_view(JNIEnv *env, jobject root, jobject child, int x, int y, int w, int h) {
  jclass vg = env->FindClass("android/view/ViewGroup");
  jmethodID add = vg ? env->GetMethodID(vg, "addView", "(Landroid/view/View;Landroid/view/ViewGroup$LayoutParams;)V") : nullptr;
  jclass lpCls = env->FindClass("android/widget/FrameLayout$LayoutParams");
  jmethodID lpCtor = lpCls ? env->GetMethodID(lpCls, "<init>", "(II)V") : nullptr;
  jobject lp = lpCtor ? env->NewObject(lpCls, lpCtor, (jint)w, (jint)h) : nullptr;
  if (!lp) { env->ExceptionClear(); return; }
  jclass mlp = env->FindClass("android/view/ViewGroup$MarginLayoutParams");
  jfieldID lm = mlp ? env->GetFieldID(mlp, "leftMargin", "I") : nullptr;
  jfieldID tm = mlp ? env->GetFieldID(mlp, "topMargin", "I") : nullptr;
  if (lm) env->SetIntField(lp, lm, x);
  if (tm) env->SetIntField(lp, tm, y);
  if (add && child) env->CallVoidMethod(root, add, child, lp);
  if (env->ExceptionCheck()) env->ExceptionClear();
  if (lp) env->DeleteLocalRef(lp);
  if (vg) env->DeleteLocalRef(vg);
  if (lpCls) env->DeleteLocalRef(lpCls);
  if (mlp) env->DeleteLocalRef(mlp);
}

void tap_native(JNIEnv *env, jclass, jint id) {
  if (id == -2) {   // 球区域 → 关闭菜单
    nm_close(env);
    return;
  }
  if (id <= 0) return;
  float cx = 0, cy = 0;
  bool found = false;
  {
    std::lock_guard<std::mutex> lk(g_nm_mu);
    for (auto &b : g_nm_btns) {
      if (b.id == id) { cx = (float)b.x + b.w * 0.5f; cy = (float)b.y + b.h * 0.5f; found = true; break; }
    }
  }
  if (found) {
    flog("nmenu: native tap id=%d", id);
    nm_tap(env, cx, cy);
  }
}

void nm_setup_native_touch(JNIEnv *env) {
  if (!env || g_tap_listener) { if (g_tap_listener) g_nm_native_touch.store(true); return; }
  const std::string path = g_data_dir + "/dango-tap.dex";
  std::FILE *f = fopen(path.c_str(), "rb");
  if (!f) { flog("tap: dex missing (%s), fallback manual", path.c_str()); return; }
  fseek(f, 0, SEEK_END);
  const long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (n <= 0 || n > 1024 * 1024) { fclose(f); flog("tap: dex size bad"); return; }
  std::vector<unsigned char> dex((size_t)n);
  const size_t got = fread(dex.data(), 1, dex.size(), f);
  fclose(f);
  if (got != dex.size()) { flog("tap: dex read short"); return; }
  jclass bbCls = env->FindClass("java/nio/ByteBuffer");
  jmethodID wrap = bbCls ? env->GetStaticMethodID(bbCls, "wrap", "([B)Ljava/nio/ByteBuffer;") : nullptr;
  jbyteArray arr = env->NewByteArray((jsize)dex.size());
  env->SetByteArrayRegion(arr, 0, (jsize)dex.size(), (const jbyte *)dex.data());
  jobject buf = wrap ? env->CallStaticObjectMethod(bbCls, wrap, arr) : nullptr;
  if (!buf) { env->ExceptionClear(); flog("tap: ByteBuffer fail"); return; }
  jclass clCls = env->FindClass("java/lang/ClassLoader");
  jmethodID sysCl = clCls ? env->GetStaticMethodID(clCls, "getSystemClassLoader", "()Ljava/lang/ClassLoader;") : nullptr;
  jobject parent = sysCl ? env->CallStaticObjectMethod(clCls, sysCl) : nullptr;
  jclass loaderCls = env->FindClass("dalvik/system/InMemoryDexClassLoader");
  jmethodID loaderCtor = loaderCls ? env->GetMethodID(loaderCls, "<init>", "(Ljava/nio/ByteBuffer;Ljava/lang/ClassLoader;)V") : nullptr;
  jobject loader = loaderCtor ? env->NewObject(loaderCls, loaderCtor, buf, parent) : nullptr;
  if (!loader) { env->ExceptionClear(); flog("tap: InMemoryDexClassLoader fail"); return; }
  jclass clCls2 = env->FindClass("java/lang/ClassLoader");
  jmethodID loadCl = clCls2 ? env->GetMethodID(clCls2, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;") : nullptr;
  jobject cls = loadCl ? env->CallObjectMethod(loader, loadCl, env->NewStringUTF("dango.Tap")) : nullptr;
  if (!cls || env->ExceptionCheck()) { env->ExceptionClear(); flog("tap: load dango.Tap fail"); return; }
  JNINativeMethod m[2];
  m[0].name = (char *)"onTap"; m[0].signature = (char *)"(I)V"; m[0].fnPtr = (void *)&tap_native;
  m[1].name = (char *)"onLong"; m[1].signature = (char *)"(I)V"; m[1].fnPtr = (void *)&tap_native;
  const jint rc = env->RegisterNatives((jclass)cls, m, 2);
  if (rc != 0 || env->ExceptionCheck()) { env->ExceptionClear(); flog("tap: RegisterNatives rc=%d", rc); return; }
  jmethodID ctor = env->GetMethodID((jclass)cls, "<init>", "()V");
  jobject inst = ctor ? env->NewObject((jclass)cls, ctor) : nullptr;
  if (!inst) { env->ExceptionClear(); flog("tap: new Tap fail"); return; }
  g_tap_listener = env->NewGlobalRef(inst);
  g_nm_native_touch.store(true);
  flog("tap: native click listener ready");
}

static jobject nm_pb_create(JNIEnv *env, jobject ctx) {
  jclass pbCls = env->FindClass("android/widget/ProgressBar");
  if (!pbCls) { env->ExceptionClear(); return nullptr; }
  jint style = 0;
  jclass attrCls = env->FindClass("android/R$attr");
  if (attrCls) {
    jfieldID f = env->GetStaticFieldID(attrCls, "progressBarStyleHorizontal", "I");
    if (f) style = env->GetStaticIntField(attrCls, f);
  }
  if (env->ExceptionCheck()) { env->ExceptionClear(); style = 0; }
  jmethodID ctor = env->GetMethodID(pbCls, "<init>", "(Landroid/content/Context;Landroid/util/AttributeSet;I)V");
  jobject pb = ctor ? env->NewObject(pbCls, ctor, ctx, (jobject)nullptr, style) : nullptr;
  if (env->ExceptionCheck()) { env->ExceptionClear(); return nullptr; }
  if (pb) {
    jmethodID setMax = env->GetMethodID(pbCls, "setMax", "(I)V");
    if (setMax) env->CallVoidMethod(pb, setMax, (jint)1000);
    jclass cslCls = env->FindClass("android/content/res/ColorStateList");
    jmethodID valueOf = cslCls ? env->GetStaticMethodID(cslCls, "valueOf", "(I)Landroid/content/res/ColorStateList;") : nullptr;
    jobject csl = valueOf ? env->CallStaticObjectMethod(cslCls, valueOf, (jint)0xFF7FE7FF) : nullptr;
    if (csl) {
      jmethodID setTint = env->GetMethodID(pbCls, "setProgressTintList", "(Landroid/content/res/ColorStateList;)V");
      if (setTint) env->CallVoidMethod(pb, setTint, csl);
      jobject csl2 = valueOf ? env->CallStaticObjectMethod(cslCls, valueOf, (jint)0x55FFFFFF) : nullptr;
      jmethodID setBgTint = env->GetMethodID(pbCls, "setProgressBackgroundTintList", "(Landroid/content/res/ColorStateList;)V");
      if (setBgTint && csl2) env->CallVoidMethod(pb, setBgTint, csl2);
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
  }
  if (pbCls) env->DeleteLocalRef(pbCls);
  return pb;
}

static void nm_pb_clear(JNIEnv *env) {
  std::lock_guard<std::mutex> lk(g_pb_mu);
  if (g_nm_pb && env) env->DeleteGlobalRef(g_nm_pb);
  g_nm_pb = nullptr;
  g_nm_pb_w = 0; g_nm_pb_h = 0;
  g_nm_pb_drag.store(false);
}

static void nm_pb_set_progress(int v) {
  if (!g_vm) return;
  // 全程持锁：避免主线程 nm_rebuild/nm_close 删除 GlobalRef 时绘制线程还在用旧引用（曾导致崩溃）
  std::lock_guard<std::mutex> lk(g_pb_mu);
  if (!g_nm_pb) return;
  JNIEnv *env = nullptr; bool attached = false;
  if (g_vm->GetEnv((void **)&env, JNI_VERSION_1_6) == JNI_EDETACHED) {
    if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return;
    attached = true;
  }
  jclass pbCls = env->FindClass("android/widget/ProgressBar");
  jmethodID setProg = pbCls ? env->GetMethodID(pbCls, "setProgress", "(I)V") : nullptr;
  if (setProg) env->CallVoidMethod(g_nm_pb, setProg, (jint)v);
  if (env->ExceptionCheck()) env->ExceptionClear();
  if (attached) g_vm->DetachCurrentThread();
}

static bool nm_pb_hit(float x, float y) {
  if (g_nm_pb_w <= 0) return false;
  return x >= g_nm_pb_x && x <= g_nm_pb_x + g_nm_pb_w && y >= g_nm_pb_y && y <= g_nm_pb_y + g_nm_pb_h;
}

static void nm_pb_touch(JNIEnv *env, float x, bool commit) {
  const int dur = g_dur_ms.load();
  if (dur <= 0) return;
  float f = (x - (float)g_nm_pb_x - 12.0f) / (float)std::max(1, g_nm_pb_w - 24);
  if (f < 0.0f) f = 0.0f;
  if (f > 1.0f) f = 1.0f;
  nm_pb_set_progress((int)(f * 1000.0f));
  if (commit) {
    const int ms = (int)(f * (float)dur);
    g_pos_ms.store(ms);
    extern std::atomic<long long> g_pos_sample_mono;
    g_pos_sample_mono.store(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    g_seek_req.store(ms);
    flog("nmenu: pb seek -> %d ms", ms);
  }
}

static void nm_progress_tick() {
  if (!g_nm_on.load() || g_nm_page != 0) return;
  if (g_nm_pb_drag.load()) return;
  static long long last = 0;
  const long long now = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
  if (now - last < 250) return;
  last = now;
  const int dur = g_dur_ms.load();
  if (dur <= 0) return;
  int pos = g_pos_ms.load();
  if (pos < 0) pos = 0;
  if (pos > dur) pos = dur;
  nm_pb_set_progress((int)((long long)pos * 1000 / dur));
}

static jobject nm_button(JNIEnv *env, jobject root, jobject ctx, int id, int x, int y, int w, int h,
                         const char *label, float sizePx) {
  jobject tv = nm_text(env, ctx, label, sizePx, 0xFFEDEDED);
  if (!tv) return nullptr;
  jclass vc = env->FindClass("android/view/View");
  jmethodID setBg = vc ? env->GetMethodID(vc, "setBackgroundColor", "(I)V") : nullptr;
  if (setBg) env->CallVoidMethod(tv, setBg, 0x9926282Cu);
  {
    jclass vc2 = env->FindClass("android/view/View");
    jmethodID setId = vc2 ? env->GetMethodID(vc2, "setId", "(I)V") : nullptr;
    if (setId) env->CallVoidMethod(tv, setId, (jint)id);
    jmethodID setClick = vc2 ? env->GetMethodID(vc2, "setClickable", "(Z)V") : nullptr;
    if (setClick) env->CallVoidMethod(tv, setClick, JNI_TRUE);
    if (g_tap_listener) {
      jmethodID setL = vc2 ? env->GetMethodID(vc2, "setOnClickListener", "(Landroid/view/View$OnClickListener;)V") : nullptr;
      if (setL) env->CallVoidMethod(tv, setL, g_tap_listener);
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
  }
  nm_add_view(env, root, tv, x, y, w, h);
  jobject tg = env->NewGlobalRef(tv);
  g_nm_btns.push_back({id, x, y, w, h, tv, tg});
  return tv;
}

// 让按钮里的文字支持两行（长歌名不截断）
static void nm_multiline(JNIEnv *env, jobject tv) {
  if (!env || !tv) return;
  jclass tvc = env->FindClass("android/widget/TextView");
  if (!tvc) { env->ExceptionClear(); return; }
  jmethodID setSingle = env->GetMethodID(tvc, "setSingleLine", "(Z)V");
  jmethodID setMax = env->GetMethodID(tvc, "setMaxLines", "(I)V");
  jmethodID setGrav = env->GetMethodID(tvc, "setGravity", "(I)V");
  if (setSingle) env->CallVoidMethod(tv, setSingle, JNI_FALSE);
  if (setMax) env->CallVoidMethod(tv, setMax, (jint)2);
  if (setGrav) env->CallVoidMethod(tv, setGrav, (jint)0x11);   // CENTER
  if (env->ExceptionCheck()) env->ExceptionClear();
}

static const char *nm_style_name(int i) {
  static const char *n[] = {"经典", "波浪", "呼吸", "弹跳", "扫光", "Folia", "文闪"};
  return (i >= 0 && i < 7) ? n[i] : "经典";
}
static const char *nm_theme_name(int i) {
  static const char *n[] = {"青", "粉紫", "橙金", "青绿", "纯白", "彩虹"};
  return (i >= 0 && i < 6) ? n[i] : "青";
}

void nm_close(JNIEnv *env);

static jobject nm_qr_bitmap(JNIEnv *) { return nullptr; }


void nm_qr_hide(JNIEnv *) {}


void nm_qr_show(JNIEnv *) {}


void save_cookie();

static std::string webview_cookie(JNIEnv *, const char *) { return {}; }


// 尝试从 WebView cookie 中提取 MUSIC_U 并保存
bool login_from_webview_cookie(JNIEnv *) { return false; }


void nm_web_login_open(JNIEnv *) {}


void nm_web_login_close(JNIEnv *) {}




// 登录相关前向声明（定义在文件后部）
extern std::atomic<int> g_login_state;
extern std::atomic<bool> g_login_busy;
extern std::mutex g_login_mu;
extern std::string g_cookie, g_qr_payload, g_qr_matrix;
extern int g_qr_size;
void build_qr();
void save_cookie();
std::string json_str_field(const std::string &js, const std::string &key);
int json_int_field(const std::string &js, const std::string &key);
long long json_ll_field(const std::string &js, const std::string &key);

// ===================== HTTP POST + 网易云 Bodian 扫码登录 =====================
static std::string url_encode(const std::string &s) {
  static const char *hex = "0123456789ABCDEF";
  std::string o;
  for (unsigned char c : s) {
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') o += (char)c;
    else { o += '%'; o += hex[c >> 4]; o += hex[c & 15]; }
  }
  return o;
}

std::string http_post_form(const std::string &url, const std::string &body,
                           const std::string &ua, const std::string &cookie,
                           const std::string &referer, std::string *setcookies) {
  std::string out;
  if (!g_vm) return out;
  JNIEnv *env = nullptr;
  bool attached = false;
  if (g_vm->GetEnv((void **)&env, JNI_VERSION_1_6) == JNI_EDETACHED) {
    if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return out;
    attached = true;
  }
  auto done = [&]() { if (attached) g_vm->DetachCurrentThread(); };
  jclass urlCls = env->FindClass("java/net/URL");
  jmethodID ctor = urlCls ? env->GetMethodID(urlCls, "<init>", "(Ljava/lang/String;)V") : nullptr;
  jobject u = ctor ? env->NewObject(urlCls, ctor, env->NewStringUTF(url.c_str())) : nullptr;
  if (!u || env->ExceptionCheck()) { env->ExceptionClear(); done(); return out; }
  jmethodID openM = env->GetMethodID(urlCls, "openConnection", "()Ljava/net/URLConnection;");
  jobject conn = env->CallObjectMethod(u, openM);
  if (!conn || env->ExceptionCheck()) { env->ExceptionClear(); done(); return out; }
  jclass hcCls = env->FindClass("java/net/HttpURLConnection");
  jmethodID setM = hcCls ? env->GetMethodID(hcCls, "setRequestMethod", "(Ljava/lang/String;)V") : nullptr;
  jmethodID setDo = hcCls ? env->GetMethodID(hcCls, "setDoOutput", "(Z)V") : nullptr;
  if (setM) env->CallVoidMethod(conn, setM, env->NewStringUTF("POST"));
  if (setDo) env->CallVoidMethod(conn, setDo, JNI_TRUE);
  jclass connCls = env->FindClass("java/net/URLConnection");
  jmethodID setH = connCls ? env->GetMethodID(connCls, "setRequestProperty", "(Ljava/lang/String;Ljava/lang/String;)V") : nullptr;
  if (setH) {
    env->CallVoidMethod(conn, setH, env->NewStringUTF("Content-Type"), env->NewStringUTF("application/x-www-form-urlencoded"));
    env->CallVoidMethod(conn, setH, env->NewStringUTF("User-Agent"), env->NewStringUTF(ua.c_str()));
    env->CallVoidMethod(conn, setH, env->NewStringUTF("Referer"), env->NewStringUTF(referer.c_str()));
    if (!cookie.empty()) env->CallVoidMethod(conn, setH, env->NewStringUTF("Cookie"), env->NewStringUTF(cookie.c_str()));
    env->CallVoidMethod(conn, setH, env->NewStringUTF("Accept-Encoding"), env->NewStringUTF("identity"));
    env->CallVoidMethod(conn, setH, env->NewStringUTF("Accept"), env->NewStringUTF("*/*"));
  }
  {
    jmethodID flm = hcCls ? env->GetMethodID(hcCls, "setFixedLengthStreamingMode", "(I)V") : nullptr;
    flog("dbg: flm=%p doOutput=%p", (void *)flm, (void *)setDo);
    if (flm) { env->CallVoidMethod(conn, flm, (jint)body.size()); if (env->ExceptionCheck()) jni_log_exception(env, "fixedLen"); }
  }
  jmethodID getOS = hcCls ? env->GetMethodID(hcCls, "getOutputStream", "()Ljava/io/OutputStream;") : nullptr;
  jobject os = getOS ? env->CallObjectMethod(conn, getOS) : nullptr;
  flog("dbg: getOS=%p os=%p exc=%d", (void *)getOS, (void *)os, (int)env->ExceptionCheck());
  if (env->ExceptionCheck()) jni_log_exception(env, "getOutputStream");
  if (os) {
    jclass osCls = env->FindClass("java/io/OutputStream");
    jmethodID writeM = osCls ? env->GetMethodID(osCls, "write", "([B)V") : nullptr;
    if (writeM) {
      jbyteArray arr = env->NewByteArray((jsize)body.size());
      env->SetByteArrayRegion(arr, 0, (jsize)body.size(), (const jbyte *)body.data());
      env->CallVoidMethod(os, writeM, arr);
      if (env->ExceptionCheck()) { jni_log_exception(env, "POST write"); }
    }
    jmethodID flushM = osCls ? env->GetMethodID(osCls, "flush", "()V") : nullptr;
    if (flushM) env->CallVoidMethod(os, flushM);
    jmethodID closeM = osCls ? env->GetMethodID(osCls, "close", "()V") : nullptr;
    if (closeM) env->CallVoidMethod(os, closeM);
  }
  if (env->ExceptionCheck()) env->ExceptionClear();
  // 响应码 + Set-Cookie
  jmethodID getRC = hcCls ? env->GetMethodID(hcCls, "getResponseCode", "()I") : nullptr;
  int rc = 0;
  if (getRC) { rc = env->CallIntMethod(conn, getRC); if (env->ExceptionCheck()) env->ExceptionClear(); }
  if (setcookies) {
    jmethodID gfk = hcCls ? env->GetMethodID(hcCls, "getHeaderFieldKey", "(I)Ljava/lang/String;") : nullptr;
    jmethodID gfv = hcCls ? env->GetMethodID(hcCls, "getHeaderField", "(I)Ljava/lang/String;") : nullptr;
    for (int i = 0; gfk && gfv && i < 64; ++i) {
      jstring k = (jstring)env->CallObjectMethod(conn, gfk, i);
      jstring v = (jstring)env->CallObjectMethod(conn, gfv, i);
      if (!k || !v) continue;
      const char *kc = env->GetStringUTFChars(k, nullptr);
      const char *vc = env->GetStringUTFChars(v, nullptr);
      if (kc && vc && std::string(kc).find("Cookie") != std::string::npos) setcookies->append(vc).append("\n");
      if (kc) env->ReleaseStringUTFChars(k, kc);
      if (vc) env->ReleaseStringUTFChars(v, vc);
    }
  }
  jmethodID getIS = hcCls ? env->GetMethodID(hcCls, "getInputStream", "()Ljava/io/InputStream;") : nullptr;
  jobject is = getIS ? env->CallObjectMethod(conn, getIS) : nullptr;
  if (!is) {
    env->ExceptionClear();
    jmethodID getES = hcCls ? env->GetMethodID(hcCls, "getErrorStream", "()Ljava/io/InputStream;") : nullptr;
    is = getES ? env->CallObjectMethod(conn, getES) : nullptr;
  }
  jmethodID gcl = hcCls ? env->GetMethodID(hcCls, "getContentLength", "()I") : nullptr;
  int cl = gcl ? env->CallIntMethod(conn, gcl) : -99;
  flog("http diag: is=%p contentLen=%d", (void *)is, cl);
  if (is) {
    jclass isCls = env->FindClass("java/io/InputStream");
    jmethodID readM = isCls ? env->GetMethodID(isCls, "read", "([B)I") : nullptr;
    flog("http diag: isCls=%p readM=%p", (void *)isCls, (void *)readM);
    jbyteArray jbuf = env->NewByteArray(8192);
    std::string tmp(8192, '\0');
    int firstN = -99;
    while (readM) {
      jint n = env->CallIntMethod(is, readM, jbuf);
      if (firstN == -99) { firstN = (int)n; flog("http diag: first read n=%d exc=%d", (int)n, (int)env->ExceptionCheck()); }
      if (n <= 0 || env->ExceptionCheck()) { env->ExceptionClear(); break; }
      env->GetByteArrayRegion(jbuf, 0, n, (jbyte *)&tmp[0]);
      out.append(tmp.data(), (size_t)n);
      if (out.size() > 2 * 1024 * 1024) break;
    }
  }
  flog("http: POST %s rc=%d bodylen=%zu paramlen=%zu resp=%.120s", url.c_str(), rc, out.size(), body.size(), out.c_str());
  done();
  return out;
}

// eapi 请求头（设备信息 JSON）
static std::string eapi_header_json() { return {}; }


static const char *kEapiKey = "e82ckenh8dichen8";
static const char *kMusicUA = "NeteaseMusic 9.0.90/5038 (iPhone; iOS 16.2; zh_CN)";

static std::string eapi_call(const char *, const std::string &, std::string *) { return {}; }


static void weblogin_from_setcookies(const std::string &, const std::string &) {}


void login_bodian_start() {}


static void nm_build_content(JNIEnv *env, jobject root, int cx, int cy, int cardW, int cardH) {
  nm_pb_clear(env);
  { std::lock_guard<std::mutex> lk(g_nm_mu); g_nm_btns.clear(); }
  // 卡片背景
  jobject card = nm_text(env, g_overlay_activity, "", 1.0f, 0);
  {
    jclass vc = env->FindClass("android/view/View");
    jmethodID setBg = vc ? env->GetMethodID(vc, "setBackgroundColor", "(I)V") : nullptr;
    if (setBg && card) env->CallVoidMethod(card, setBg, 0xC01A1C1Fu);
  }
  nm_add_view(env, root, card, cx, cy, cardW, cardH);

  const int P = 26;
  // 标题
  jobject title = nm_text(env, g_overlay_activity, "DANGO MUSIC", 44, 0xFF7FE7FF);
  nm_add_view(env, root, title, cx + P, cy + P, cardW - P * 2, 60);
  const int topY = cy + P + 76;
  const int sideW = 300, sideX = cx + P;
  const int contentX = sideX + sideW + 26;
  const int contentW = cardW - (contentX - cx) - P;

  // 左侧分类
  static const char *cats[5] = {"播放", "歌词", "调节", "本地", "关于"};
  static const int catPage[5] = {0, 1, 5, 3, 4};   // 调节页=5
  const int catH = 84, catGap = 14;
  for (int i = 0; i < 5; ++i) {
    const int by = topY + i * (catH + catGap);
    jobject b = nm_button(env, root, g_overlay_activity, 60 + i, sideX, by, sideW, catH, cats[i], 32);
    if (catPage[i] == g_nm_page) {
      jclass tvCls = env->FindClass("android/widget/TextView");
      jmethodID setC = tvCls ? env->GetMethodID(tvCls, "setTextColor", "(I)V") : nullptr;
      if (setC && b) env->CallVoidMethod(b, setC, (jint)0xFF7FE7FF);
    }
  }
  // 左下关闭
  nm_button(env, root, g_overlay_activity, 4, sideX, cy + cardH - P - 84, sideW, 84, "✕ 关闭菜单", 30);

  int y = topY;
  const int bh = 92, gap = 18;
  auto row2 = [&](int id1, const char *l1, int id2, const char *l2) {
    int w = (contentW - 20) / 2;
    nm_button(env, root, g_overlay_activity, id1, contentX, y, w, bh, l1, 32);
    nm_button(env, root, g_overlay_activity, id2, contentX + w + 20, y, w, bh, l2, 32);
    y += bh + gap;
  };
  char buf[96];
  if (g_nm_page == 0) {
    row2(1, (!g_audio_started.load() || g_paused.load()) ? "▶ 播放" : "⏸ 暂停", 2, "⏮ 上一首");
    row2(3, "⏭ 下一首", 7, g_lyrics_on.load() ? "歌词：开" : "歌词：关");
    row2(5, "🔉 音量 -", 6, "🔊 音量 +");
    // EQ / 水下 / 立体声均已被系统拒绝或移出 UI，不再创建音频特效
    {
      const int bw5 = (contentW - 2 * 14) / 3;
      static const char *pm[3] = {"列表循环", "单曲循环", "随机播放"};
      for (int i = 0; i < 3; ++i)
        nm_button(env, root, g_overlay_activity, 97 + i, contentX + (bw5 + 14) * i, y, bw5, 70, pm[i], 26);
      y += 70 + 10;
    }
    // 歌名移到页面下方，上方加一条可拖动的进度条
    {
      const int titleH = 54;
      const int titleY = cy + cardH - P - titleH;
      const int pbH = 26;
      const int pbY = titleY - 20 - pbH;
      jobject pb = nm_pb_create(env, g_overlay_activity);
      if (pb) {
        nm_add_view(env, root, pb, contentX, pbY, contentW, pbH);
        std::lock_guard<std::mutex> lk(g_pb_mu);
        if (g_nm_pb) env->DeleteGlobalRef(g_nm_pb);
        g_nm_pb = env->NewGlobalRef(pb);
        g_nm_pb_x = contentX - 12; g_nm_pb_y = pbY - 18;
        g_nm_pb_w = contentW + 24; g_nm_pb_h = pbH + 36;
      }
      std::string nowTitle = get_now_title();
      jobject nt = nm_text(env, g_overlay_activity,
                           nowTitle.empty() ? "当前没有播放" : nowTitle.c_str(), 30, 0xFFEDEDED);
      nm_add_view(env, root, nt, contentX, titleY, contentW, titleH);
      const int dur0 = g_dur_ms.load();
      if (dur0 > 0) {
        int pos0 = g_pos_ms.load(); if (pos0 < 0) pos0 = 0; if (pos0 > dur0) pos0 = dur0;
        nm_pb_set_progress((int)((long long)pos0 * 1000 / dur0));
      }
    }
  } else if (g_nm_page == 1) {
    // 紧凑布局：所有行显式推进 y，避免重叠
    row2(8, g_lyric_random.load() ? "模式：随机" : "模式：常驻", 30, g_show_trans.load() ? "翻译副行 开" : "翻译副行 关");
    nm_button(env, root, g_overlay_activity, 58, contentX, y, contentW, 72,
              g_wrap_enabled.load() ? "长句换行 开" : "长句换行 关", 26);
    y += 72 + 12;
    {
      jobject lbl1 = nm_text(env, g_overlay_activity, "歌词样式", 24, 0xFFB9B9B9);
      nm_add_view(env, root, lbl1, contentX, y, contentW, 30); y += 34;
      const int cw3 = (contentW - 3 * 14) / 4;
      for (int i = 0; i < 7; ++i) {
        const int col = i % 4, row = i / 4;
        nm_button(env, root, g_overlay_activity, 10 + i, contentX + (cw3 + 14) * col,
                  y + row * 72, cw3, 66, nm_style_name(i), 24);
      }
      y += 72 * 2 + 10;
    }
    {
      jobject lbl2 = nm_text(env, g_overlay_activity, "主题色", 24, 0xFFB9B9B9);
      nm_add_view(env, root, lbl2, contentX, y, contentW, 30); y += 34;
      const int cw4 = (contentW - 3 * 14) / 4;
      for (int i = 0; i < 6; ++i) {
        const int col = i % 4, row = i / 4;
        nm_button(env, root, g_overlay_activity, 20 + i, contentX + (cw4 + 14) * col,
                  y + row * 72, cw4, 66, nm_theme_name(i), 24);
      }
      y += 72 * 2 + 10;
    }
    {
      static const char *gl[2] = {"辉光 标准", "辉光 强"};
      const int gw = (contentW - 14) / 2;
      for (int i = 0; i < 2; ++i)
        nm_button(env, root, g_overlay_activity, 108 + i, contentX + (gw + 14) * i, y, gw, 70, gl[i], 26);
      y += 70 + 10;
    }
  } else if (g_nm_page == 5) {
    // 「调节」页：间距 / 停留 / 字号 / 提前 / 联网歌词
    {
      static const char *spNames[3] = {"间距 紧凑", "间距 标准", "间距 宽松"};
      const int sw2 = (contentW - 2 * 14) / 3;
      for (int i = 0; i < 3; ++i)
        nm_button(env, root, g_overlay_activity, 86 + i, contentX + (sw2 + 14) * i, y, sw2, 68, spNames[i], 24);
      y += 68 + 10;
    }
    {
      static const char *lgNames[3] = {"停留 短", "停留 标准", "停留 长"};
      const int lw = (contentW - 2 * 14) / 3;
      for (int i = 0; i < 3; ++i)
        nm_button(env, root, g_overlay_activity, 92 + i, contentX + (lw + 14) * i, y, lw, 68, lgNames[i], 24);
      y += 68 + 10;
    }
    {
      const int sw = (contentW - 2 * 14) / 3;
      nm_button(env, root, g_overlay_activity, 40, contentX, y, sw, 68, "字号 -", 26);
      snprintf(buf, sizeof(buf), "字号 %d%%", g_lyric_scale.load());
      nm_button(env, root, g_overlay_activity, 41, contentX + sw + 14, y, sw, 68, buf, 26);
      nm_button(env, root, g_overlay_activity, 42, contentX + (sw + 14) * 2, y, sw, 68, "字号 +", 26);
      y += 68 + 10;
    }
    {
      const int sw = (contentW - 2 * 14) / 3;
      nm_button(env, root, g_overlay_activity, 110, contentX, y, sw, 68, "提前 -", 26);
      snprintf(buf, sizeof(buf), "提前 %dms", g_line_lead.load());
      nm_button(env, root, g_overlay_activity, 111, contentX + sw + 14, y, sw, 68, buf, 26);
      nm_button(env, root, g_overlay_activity, 112, contentX + (sw + 14) * 2, y, sw, 68, "提前 +", 26);
      y += 68 + 10;
    }
    {
      nm_button(env, root, g_overlay_activity, 130, contentX, y, contentW, 68,
                g_online_lyrics.load() ? "联网歌词：开" : "联网歌词：关（仅用本地 .lrc）", 26);
      y += 68 + 10;   // 给后面的同步/位置行留出空间（原来漏了这行导致重叠）
    }
    {
      const int bw5p = (contentW - 2 * 14) / 3;
      const int bw6 = (contentW - 2 * 14) / 3;
      nm_button(env, root, g_overlay_activity, 100, contentX, y, bw6, 70, "同步 -0.1s", 24);
      char sybuf[48];
      snprintf(sybuf, sizeof(sybuf), "同步 %+.1fs", (double)g_lyric_sync_ms.load() / 1000.0);
      nm_button(env, root, g_overlay_activity, 101, contentX + bw6 + 14, y, bw6, 70, sybuf, 24);
      nm_button(env, root, g_overlay_activity, 102, contentX + (bw6 + 14) * 2, y, bw6, 70, "同步 +0.1s", 24);
      y += 70 + 10;
      static const char *ps[3] = {"位置 近", "位置 标准", "位置 远"};
      for (int i = 0; i < 3; ++i)
        nm_button(env, root, g_overlay_activity, 105 + i, contentX + (bw5p + 14) * i, y, bw5p, 70, ps[i], 26);
      y += 70 + 10;
    }
    nm_button(env, root, g_overlay_activity, 132, contentX, y, contentW, 72,
              g_show_cockpit.load() ? "驾驶舱歌词：开" : "驾驶舱歌词：关", 26);
    y += 72 + 10;
    {
      const int sw = (contentW - 2 * 14) / 3;
      nm_button(env, root, g_overlay_activity, 133, contentX, y, sw, 68, "驾驶舱字号 -", 24);
      snprintf(buf, sizeof(buf), "驾驶舱字号 %d%%", g_cockpit_scale.load());
      nm_button(env, root, g_overlay_activity, 134, contentX + sw + 14, y, sw, 68, buf, 24);
      nm_button(env, root, g_overlay_activity, 135, contentX + (sw + 14) * 2, y, sw, 68, "驾驶舱字号 +", 24);
      y += 68 + 10;
    }
    nm_button(env, root, g_overlay_activity, 136, contentX, y, contentW, 68,
              g_cockpit_left.load() ? "驾驶舱位置：左" : "驾驶舱位置：右", 26);
  } else if (g_nm_page == 3) {
    if (g_local_tracks.empty()) { auto_import_music(); extract_zips_in_music_dir(); scan_local_music(); }
    {
      char lblbuf[512];
      const long long nowms2 = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count();
      if (!g_fs_notice.empty() && nowms2 < g_fs_notice_until) {
        snprintf(lblbuf, sizeof(lblbuf), "%s", g_fs_notice.c_str());
      } else {
        snprintf(lblbuf, sizeof(lblbuf), "共 %zu 首 · 第 %d 页（共享目录+data/music）",
                 g_local_tracks.size(), g_local_page + 1);
      }
      jobject lbl = nm_text(env, g_overlay_activity, lblbuf, 22, 0xFFB9B9B9);
      nm_add_view(env, root, lbl, contentX, y, contentW, 44); y += 52;
    }
    const int bw = (contentW - 16) / 2;
    const int start = g_local_page * 10;
    for (int i = 0; i < 10; ++i) {
      const int idx = start + i;
      if (idx >= (int)g_local_tracks.size()) break;
      int col = i % 2, rowi = i / 2;
      std::string nm = g_local_tracks[(size_t)idx].first;
      { size_t dot = nm.rfind('.'); if (dot != std::string::npos && dot > 0) nm = nm.substr(0, dot); }
      // 列表显示完整「歌名 - 歌手」（不再猜测前缀是歌手还是歌名）
      {
        std::string baseKey = g_local_tracks[(size_t)idx].first;
        size_t bk = baseKey.rfind('.');
        if (bk != std::string::npos) baseKey = baseKey.substr(0, bk);
        std::string cached = title_cache_get(baseKey);
        if (!cached.empty()) nm = cached;
      }
      nm = utf8_truncate(nm, 60);
      if (g_local_delete_mode.load() && g_local_pending.load() == idx) nm = "⚠ " + nm;
      {
        const int bid = (i < 8) ? (70 + i) : (79 + (i - 8));
        jobject lb = nm_button(env, root, g_overlay_activity, bid, contentX + col * (bw + 16), y + rowi * 96, bw, 92, nm.c_str(), 19);
        nm_multiline(env, lb);
        // 正在播放的那首高亮
        if (idx == g_local_cur.load()) {
          jclass tvCls = env->FindClass("android/widget/TextView");
          jmethodID setC = tvCls ? env->GetMethodID(tvCls, "setTextColor", "(I)V") : nullptr;
          if (setC && lb) env->CallVoidMethod(lb, setC, (jint)0xFF7FE7FF);
          if (env->ExceptionCheck()) env->ExceptionClear();
        }
      }
    }
    {
      const int bw3 = (contentW - 2 * 16) / 3;
      const int by3 = y + 5 * 96 + 6;
      nm_button(env, root, g_overlay_activity, 78, contentX, by3, bw3, 80, "重新扫描", 26);
      nm_button(env, root, g_overlay_activity, 90, contentX + bw3 + 16, by3, bw3, 80, "上一页", 26);
      nm_button(env, root, g_overlay_activity, 91, contentX + (bw3 + 16) * 2, by3, bw3, 80, "下一页", 26);
      // 导入按钮已移除（系统选择器回调会崩溃）
      {
        const int bw4 = (contentW - 16) / 2;
        nm_button(env, root, g_overlay_activity, 121, contentX, by3 + 96, bw4, 84,
                  "📋 复制路径", 26);
        nm_button(env, root, g_overlay_activity, 137, contentX + bw4 + 16, by3 + 96, bw4, 84,
                  "📁 创建文件夹", 26);
      }
      {
        std::string delLabel = "删除模式：关";
        if (g_local_delete_mode.load()) {
          delLabel = (g_local_pending.load() >= 0) ? "再点同一首确认删除" : "删除模式：开（点歌名选中）";
        }
        nm_button(env, root, g_overlay_activity, 96, contentX, by3 + 192, contentW, 80, delLabel.c_str(), 26);
      }
    }
  } else {
    int sw = (contentW - 2 * 16) / 3;
    nm_button(env, root, g_overlay_activity, 43, contentX, y, sw, 84, "球 -", 30);
    snprintf(buf, sizeof(buf), "球 %d%%", g_ball_scale.load());
    nm_button(env, root, g_overlay_activity, 44, contentX + sw + 16, y, sw, 84, buf, 30);
    nm_button(env, root, g_overlay_activity, 45, contentX + (sw + 16) * 2, y, sw, 84, "球 +", 30);
    y += 84 + 20;
    jobject ver = nm_text(env, g_overlay_activity, (std::string("DangoMusic v") + kDangoVer + " · 基岩版原生重写").c_str(), 24, 0xFF8C8C8C);
    nm_add_view(env, root, ver, contentX, y, contentW, 50);
    y += 60;
    {
      std::string nowTitle = get_now_title();
      jobject tl = nm_text(env, g_overlay_activity, nowTitle.empty() ? "当前没有播放" : nowTitle.c_str(), 28, 0xFFEDEDED);
      nm_add_view(env, root, tl, contentX, y, contentW, 44);
      y += 50;
    }
  }

}

void nm_open(JNIEnv *env) {
  if (g_nm_page == 2) g_nm_page = 0;   // 网易云入口已关闭
  // 原生点击方案不可用（启动器悬浮层截走触摸），保持手动判定
  // if (!g_nm_native_touch.load() && env) nm_setup_native_touch(env);
  if (!env || g_nm_on.load()) return;
  if (!g_overlay_activity) { flog("nmenu: no activity"); return; }
  if (g_phys_w.load() <= 0) { query_display_size(env); }
  g_nm_pw = g_phys_w.load() > 0 ? g_phys_w.load() : 2400;
  g_nm_ph = g_phys_h.load() > 0 ? g_phys_h.load() : 1200;
  const int pw = g_nm_pw, ph = g_nm_ph;
  const int cardW = pw * 3 / 4, cardH = ph * 3 / 4;
  const int cx = (pw - cardW) / 2, cy = (ph - cardH) / 2;
  g_nm_card_x = cx; g_nm_card_y = cy; g_nm_card_w = cardW; g_nm_card_h = cardH;

  jclass flCls = env->FindClass("android/widget/FrameLayout");
  jmethodID flCtor = flCls ? env->GetMethodID(flCls, "<init>", "(Landroid/content/Context;)V") : nullptr;
  jobject root = flCtor ? env->NewObject(flCls, flCtor, g_overlay_activity) : nullptr;
  if (!root) { env->ExceptionClear(); flog("nmenu: no root"); return; }

  nm_build_content(env, root, cx, cy, cardW, cardH);
  // 窗口
  jclass wmpCls = env->FindClass("android/view/WindowManager$LayoutParams");
  jmethodID wmpCtor = wmpCls ? env->GetMethodID(wmpCls, "<init>", "(IIIII)V") : nullptr;
  const int menuFlags = g_nm_native_touch.load() ? (16 | 0x100) : (8 | 16 | 0x100);
  jobject wmp = wmpCtor ? env->NewObject(wmpCls, wmpCtor, -1, -1, 1000, menuFlags, -3) : nullptr;
  if (!wmp) { env->ExceptionClear(); flog("nmenu: no wmp"); return; }
  jclass ctxCls = env->FindClass("android/content/Context");
  jmethodID gss = ctxCls ? env->GetMethodID(ctxCls, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;") : nullptr;
  jobject wm = gss ? env->CallObjectMethod(g_overlay_activity, gss, env->NewStringUTF("window")) : nullptr;
  jclass wmCls = env->FindClass("android/view/WindowManager");
  jclass vgCls = env->FindClass("android/view/ViewGroup");
  jmethodID addWm = wmCls ? env->GetMethodID(wmCls, "addView", "(Landroid/view/View;Landroid/view/ViewGroup$LayoutParams;)V") : nullptr;
  if (!wm || !addWm) { env->ExceptionClear(); flog("nmenu: no wm"); return; }
  if (g_nm_native_touch.load()) {
    // 根视图可点：拦截按钮外的触摸（不掉给游戏）
    jclass vc3 = env->FindClass("android/view/View");
    jmethodID setClick3 = vc3 ? env->GetMethodID(vc3, "setClickable", "(Z)V") : nullptr;
    jmethodID setL3 = vc3 ? env->GetMethodID(vc3, "setOnClickListener", "(Landroid/view/View$OnClickListener;)V") : nullptr;
    if (setClick3) env->CallVoidMethod(root, setClick3, JNI_TRUE);
    if (setL3 && g_tap_listener) env->CallVoidMethod(root, setL3, g_tap_listener);
    // 球区域热点：点球关闭菜单
    jclass vCls5 = env->FindClass("android/view/View");
    jmethodID vCtor5 = vCls5 ? env->GetMethodID(vCls5, "<init>", "(Landroid/content/Context;)V") : nullptr;
    jobject spot = (vCtor5 && g_overlay_activity) ? env->NewObject(vCls5, vCtor5, g_overlay_activity) : nullptr;
    if (spot) {
      jmethodID setBg5 = vCls5 ? env->GetMethodID(vCls5, "setBackgroundColor", "(I)V") : nullptr;
      if (setBg5) env->CallVoidMethod(spot, setBg5, 0);
      jmethodID setId5 = vCls5 ? env->GetMethodID(vCls5, "setId", "(I)V") : nullptr;
      if (setId5) env->CallVoidMethod(spot, setId5, (jint)-2);
      if (setClick3) env->CallVoidMethod(spot, setClick3, JNI_TRUE);
      if (setL3 && g_tap_listener) env->CallVoidMethod(spot, setL3, g_tap_listener);
      const float bx5 = g_ball_x.load(), by5 = g_ball_y.load();
      nm_add_view(env, root, spot, (int)(bx5 - g_overlay_w * 0.7f), (int)(by5 - g_overlay_w * 0.7f),
                  (int)(g_overlay_w * 1.4f), (int)(g_overlay_w * 1.4f));
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
  }
  env->CallVoidMethod(wm, addWm, root, wmp);
  if (env->ExceptionCheck()) { jni_log_exception(env, "nmenu addView"); return; }
  g_nm_root = env->NewGlobalRef(root);
  g_nm_wm = env->NewGlobalRef(wm);
  g_nm_wmp = env->NewGlobalRef(wmp);
  g_nm_on.store(true);
  g_menu_open.store(true);
  g_menu_soft.store(false);
  nm_update(env);   // 打开时刷新一次所有按钮状态/高亮
  flog("nmenu1200: page=%d opened (%dx%d card %dx%d)", g_nm_page, pw, ph, cardW, cardH);
}

void nm_rebuild(JNIEnv *env) {
  if (!env) return;
  if (!g_nm_on.load() || !g_nm_root) { nm_open(env); return; }
  jclass vgCls = env->FindClass("android/view/ViewGroup");
  jmethodID rav = vgCls ? env->GetMethodID(vgCls, "removeAllViews", "()V") : nullptr;
  if (rav) env->CallVoidMethod(g_nm_root, rav);
  if (env->ExceptionCheck()) env->ExceptionClear();
  const int pw = g_nm_pw, ph = g_nm_ph;
  const int cardW = pw * 3 / 4, cardH = ph * 3 / 4;
  const int cx = (pw - cardW) / 2, cy = (ph - cardH) / 2;
  g_nm_card_x = cx; g_nm_card_y = cy; g_nm_card_w = cardW; g_nm_card_h = cardH;
  nm_build_content(env, g_nm_root, cx, cy, cardW, cardH);
  nm_update(env);
}

void nm_close(JNIEnv *env) {
  if (!g_nm_on.load()) return;
  g_nm_on.store(false);
  g_menu_open.store(false);
  nm_pb_clear(env);
  if (env && g_nm_wm && g_nm_root) {
    jclass wmCls = env->FindClass("android/view/WindowManager");
    jclass vgCls = env->FindClass("android/view/ViewGroup");
    jmethodID rm = wmCls ? env->GetMethodID(wmCls, "removeView", "(Landroid/view/View;)V") : nullptr;
    if (rm) env->CallVoidMethod(g_nm_wm, rm, g_nm_root);
    if (env->ExceptionCheck()) env->ExceptionClear();
  }
  {
    std::lock_guard<std::mutex> lk(g_nm_mu);
    for (auto &b : g_nm_btns) if (b.tvGlobal && env) env->DeleteGlobalRef(b.tvGlobal);
    g_nm_btns.clear();
  }
  nm_qr_hide(env);
  nm_web_login_close(env);
  if (env) {
    if (g_nm_root) env->DeleteGlobalRef(g_nm_root);
    if (g_nm_wm) env->DeleteGlobalRef(g_nm_wm);
    if (g_nm_wmp) env->DeleteGlobalRef(g_nm_wmp);
  }
  g_nm_root = nullptr; g_nm_wm = nullptr; g_nm_wmp = nullptr;
  flog("nmenu: closed");
}

static void nm_set_text(JNIEnv *env, jobject tv, const char *s, jint color) {
  if (!env || !tv) return;
  jclass tvCls = env->FindClass("android/widget/TextView");
  jmethodID setT = tvCls ? env->GetMethodID(tvCls, "setText", "(Ljava/lang/CharSequence;)V") : nullptr;
  jmethodID setC = tvCls ? env->GetMethodID(tvCls, "setTextColor", "(I)V") : nullptr;
  if (setT) {
    jstring js = env->NewStringUTF(s ? s : "");
    if (js) {
      env->CallVoidMethod(tv, setT, js);
      env->DeleteLocalRef(js);
    }
  }
  if (setC) env->CallVoidMethod(tv, setC, color);
  if (env->ExceptionCheck()) env->ExceptionClear();
  if (tvCls) env->DeleteLocalRef(tvCls);
}

std::string jni_http_get(const std::string &url);
std::vector<unsigned char> jni_http_get_bytes(const std::string &url);
thread_local std::string g_http_ref_override;   // 非空时替换默认 Referer（QQ 音乐接口需要）

void request_cover(long long song_id) {
  (void)song_id;
  return;   // 专辑封面功能已移除
  if (song_id <= 0) return;
  if (g_cover_id.load() == song_id && !g_cover_busy.load()) return;
  if (g_cover_busy.exchange(true)) {
    g_cover_pending.store(song_id);   // 正在下载：记下最新请求，完成后自动补拉
    return;
  }
  g_cover_id.store(song_id);
  {
    // 换歌先清掉旧封面，避免显示上一首的图
    std::lock_guard<std::mutex> lk(g_cover_mu);
    g_cover_png.clear();
  }
  std::thread([song_id] {
    std::string js = jni_http_get("https://music.163.com/api/song/detail?ids=[" +
                                  std::to_string(song_id) + "]");
    std::string pic = json_str_field(js, "picUrl");
    flog("cover: id=%lld pic=%s", song_id, pic.c_str());
    if (!pic.empty() && pic.rfind("http", 0) == 0) {
      auto bytes = jni_http_get_bytes(pic);
      if (bytes.size() > 1024) {
        std::lock_guard<std::mutex> lk(g_cover_mu);
        g_cover_png = std::move(bytes);
        flog("cover: loaded %zu bytes", g_cover_png.size());
      }
    }
    g_cover_busy.store(false);
    const long long pend = g_cover_pending.exchange(0);
    if (pend > 0 && pend != g_cover_id.load()) request_cover(pend);
  }).detach();
}

void sync_load() {
  std::lock_guard<std::mutex> lk(g_sync_mu);
  g_sync_map.clear();
  FILE *f = fopen((g_data_dir + "/lyric_sync.txt").c_str(), "rb");
  if (!f) return;
  char line[512];
  while (fgets(line, sizeof(line), f)) {
    std::string s(line);
    const size_t eq = s.find('=');
    if (eq == std::string::npos) continue;
    std::string k = s.substr(0, eq);
    while (!k.empty() && (k.back() == '\n' || k.back() == '\r')) k.pop_back();
    if (k.empty()) continue;
    g_sync_map[k] = atoi(s.c_str() + eq + 1);
  }
  fclose(f);
  flog("sync: loaded %zu song offsets", g_sync_map.size());
}

void sync_save() {
  std::map<std::string,int> copy;
  { std::lock_guard<std::mutex> lk(g_sync_mu); copy = g_sync_map; }
  FILE *f = fopen((g_data_dir + "/lyric_sync.txt").c_str(), "wb");
  if (!f) return;
  for (auto &kv : copy) fprintf(f, "%s=%d\n", kv.first.c_str(), kv.second);
  fclose(f);
}

void sync_set_song(const std::string &key) {
  int v = 0;
  {
    std::lock_guard<std::mutex> lk(g_sync_mu);
    g_cur_song_key = key;
    auto it = g_sync_map.find(key);
    if (it != g_sync_map.end()) v = it->second;
  }
  g_lyric_sync_ms.store(v);
  flog("sync: song='%s' offset=%d", key.c_str(), v);
}

void set_notice(const std::string &t) {
  // 系统 Toast（比菜单内嵌提示明显）
  if (g_vm && g_overlay_activity) {
    JNIEnv *e = nullptr;
    if (g_vm->GetEnv((void **)&e, JNI_VERSION_1_6) == JNI_OK) {
      jclass tcls = e->FindClass("android/widget/Toast");
      jmethodID mk = tcls ? e->GetStaticMethodID(tcls, "makeText",
            "(Landroid/content/Context;Ljava/lang/CharSequence;I)Landroid/widget/Toast;") : nullptr;
      if (mk) {
        jstring js = e->NewStringUTF(t.c_str());
        jobject toast = e->CallStaticObjectMethod(tcls, mk, g_overlay_activity, js, (jint)0);
        if (toast) {
          jmethodID show = e->GetMethodID(tcls, "show", "()V");
          if (show) e->CallVoidMethod(toast, show);
          jmethodID rel = e->GetMethodID(tcls, "cancel", "()V");
          (void)rel;
        }
      }
      if (e->ExceptionCheck()) e->ExceptionClear();
    }
  }
  { std::lock_guard<std::mutex> lk(g_notice_mu); g_notice_text = t; }
  const long long nowms = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
  g_notice_until.store((int)(nowms + 1200));
  flog("notice: %s", t.c_str());
}

void nm_update(JNIEnv *env) {
  if (!env) return;
  if (g_nm_on.load()) {
    if (g_login_state.load() == 1) nm_qr_show(env);
    else nm_qr_hide(env);
  }
  std::lock_guard<std::mutex> lk(g_nm_mu);
  for (auto &b : g_nm_btns) {
    if (!b.tvGlobal) continue;
    char buf[96];
    jint col = 0xFFEDEDED;
    switch (b.id) {
      case 1: nm_set_text(env, b.tvGlobal, (!g_audio_started.load() || g_paused.load()) ? "▶ 播放" : "⏸ 暂停", col); break;
      case 7: nm_set_text(env, b.tvGlobal, g_lyrics_on.load() ? "歌词：开" : "歌词：关", col); break;
      case 8: nm_set_text(env, b.tvGlobal, g_lyric_random.load() ? "模式：随机" : "模式：常驻", col); break;
      case 30: nm_set_text(env, b.tvGlobal, g_show_trans.load() ? "翻译副行 开" : "翻译副行 关", col); break;
      case 58: nm_set_text(env, b.tvGlobal, g_wrap_enabled.load() ? "长句换行 开" : "长句换行 关", col); break;
      case 96: nm_set_text(env, b.tvGlobal, g_local_delete_mode.load() ? "删除模式：开（点歌名删除）" : "删除模式：关", col); break;
      case 85: nm_set_text(env, b.tvGlobal, g_underwater_fx.load() ? "水下音效 开（手动）" : "水下音效 关（手动）", col); break;
      case 97: case 98: case 99: {
        static const char *pm2[3] = {"列表循环", "单曲循环", "随机播放"};
        nm_set_text(env, b.tvGlobal, pm2[b.id - 97],
                    (g_play_mode.load() == b.id - 97) ? 0xFF7FE7FF : 0xFFEDEDED);
        break;
      }
      case 101: {
        char sy2[48];
        snprintf(sy2, sizeof(sy2), "同步 %+.1fs", (double)g_lyric_sync_ms.load() / 1000.0);
        nm_set_text(env, b.tvGlobal, sy2, g_lyric_sync_ms.load() != 0 ? 0xFF7FE7FF : 0xFFEDEDED);
        break;
      }
      case 105: case 106: case 107: {
        static const char *ps2[3] = {"位置 近", "位置 标准", "位置 远"};
        nm_set_text(env, b.tvGlobal, ps2[b.id - 105],
                    (g_lyric_pos.load() == b.id - 105) ? 0xFF7FE7FF : 0xFFEDEDED);
        break;
      }
      case 108: case 109:
        nm_set_text(env, b.tvGlobal, b.id == 109 ? "辉光 强" : "辉光 标准",
                    (g_glow_strong.load() == (b.id == 109)) ? 0xFF7FE7FF : 0xFFEDEDED);
        break;
      case 92: case 93: case 94:
        nm_set_text(env, b.tvGlobal,
          (const char *[]){"停留 短", "停留 标准", "停留 长"}[b.id - 92],
          (g_lyric_linger.load() == b.id - 92) ? 0xFF7FE7FF : 0xFFEDEDED);
        break;
    case 86: case 87: case 88:
        nm_set_text(env, b.tvGlobal,
          (const char *[]){"间距 紧凑", "间距 标准", "间距 宽松"}[b.id - 86],
          (g_lyric_spacing.load() == b.id - 86) ? 0xFF7FE7FF : 0xFFEDEDED);
        break;
      case 41: snprintf(buf, sizeof(buf), "字号 %d%%", g_lyric_scale.load()); nm_set_text(env, b.tvGlobal, buf, col); break;
      case 81: case 82: case 83: case 84:
        nm_set_text(env, b.tvGlobal,
          (const char *[]){"EQ 关", "EQ 低音", "EQ 流行", "EQ 人声"}[b.id - 81],
          (g_eq_preset.load() == b.id - 81) ? 0xFF7FE7FF : 0xFFEDEDED);
        break;
      case 44: snprintf(buf, sizeof(buf), "球 %d%%", g_ball_scale.load()); nm_set_text(env, b.tvGlobal, buf, col); break;
      case 111: snprintf(buf, sizeof(buf), "提前 %dms", g_line_lead.load()); nm_set_text(env, b.tvGlobal, buf, col); break;
      case 130: nm_set_text(env, b.tvGlobal, g_online_lyrics.load() ? "联网歌词：开" : "联网歌词：关（仅用本地 .lrc）", col); break;
      case 132: nm_set_text(env, b.tvGlobal, g_show_cockpit.load() ? "驾驶舱歌词：开" : "驾驶舱歌词：关", col); break;
      case 134: snprintf(buf, sizeof(buf), "驾驶舱字号 %d%%", g_cockpit_scale.load()); nm_set_text(env, b.tvGlobal, buf, col); break;
      case 136: nm_set_text(env, b.tvGlobal, g_cockpit_left.load() ? "驾驶舱位置：左" : "驾驶舱位置：右", col); break;
      default:
        if (b.id >= 10 && b.id <= 16) nm_set_text(env, b.tvGlobal, nm_style_name(b.id - 10), (g_lyric_style.load() == b.id - 10) ? 0xFF7FE7FF : 0xFFEDEDED);
        else if (b.id >= 20 && b.id <= 25) nm_set_text(env, b.tvGlobal, nm_theme_name(b.id - 20), (g_lyric_theme.load() == b.id - 20) ? 0xFF7FE7FF : 0xFFEDEDED);
        break;
    }
  }
}

void nm_selfheal(JNIEnv *env) {
  if (!g_nm_on.load() || !g_nm_root || !env) return;
  jclass vc = env->FindClass("android/view/View");
  jmethodID att = vc ? env->GetMethodID(vc, "isAttachedToWindow", "()Z") : nullptr;
  bool ok = att ? (env->CallBooleanMethod(g_nm_root, att) == JNI_TRUE) : true;
  if (env->ExceptionCheck()) env->ExceptionClear();
  if (ok) return;
  flog("nmenu: window lost -> rebuild");
  g_nm_on.store(false);
  g_menu_open.store(false);
  if (g_nm_wm && g_nm_root) {
    jclass wmCls = env->FindClass("android/view/WindowManager");
    jmethodID rm = wmCls ? env->GetMethodID(wmCls, "removeView", "(Landroid/view/View;)V") : nullptr;
    if (rm) env->CallVoidMethod(g_nm_wm, rm, g_nm_root);
    if (env->ExceptionCheck()) env->ExceptionClear();
  }
  if (g_nm_root) env->DeleteGlobalRef(g_nm_root);
  if (g_nm_wm) env->DeleteGlobalRef(g_nm_wm);
  if (g_nm_wmp) env->DeleteGlobalRef(g_nm_wmp);
  g_nm_root = nullptr; g_nm_wm = nullptr; g_nm_wmp = nullptr;
  {
    std::lock_guard<std::mutex> lk(g_nm_mu);
    for (auto &b : g_nm_btns) if (b.tvGlobal) env->DeleteGlobalRef(b.tvGlobal);
    g_nm_btns.clear();
  }
}

int nm_hit_test(float x, float y) {
  std::lock_guard<std::mutex> lk(g_nm_mu);
  // 1) 精确命中（不含扩展）
  for (auto &b : g_nm_btns)
    if (x >= b.x - 6 && x <= b.x + b.w + 6 && y >= b.y - 12 && y <= b.y + b.h + 12) return b.id;
  // 2) 右侧扩展 12px：修复“点按钮靠右处会点到下一个”的偏移问题
  //    （只对没被任何按钮覆盖的点生效，所以不会抢隔壁按钮左侧的位置）
  for (auto &b : g_nm_btns)
    if (x >= b.x && x <= b.x + b.w + 16 && y >= b.y && y <= b.y + b.h) return b.id;
  // 3) 宽松：按钮中心附近
  float best = 1e18f;
  int bestId = 0;
  for (auto &b : g_nm_btns) {
    const float cx = (float)b.x + b.w * 0.5f, cy = (float)b.y + b.h * 0.5f;
    const float dx = std::fabs(x - cx), dy = std::fabs(y - cy);
    if (dx > b.w * 0.25f || dy > b.h * 0.5f) continue;
    const float d = dx * dx + dy * dy;
    if (d < best) { best = d; bestId = b.id; }
  }
  return bestId;
}

void nm_tap(JNIEnv *env, float x, float y) {
  int hit = nm_hit_test(x, y);
  if (hit == 0) {
    std::lock_guard<std::mutex> lk(g_nm_mu);
    flog("nmenu: no hit at (%.0f,%.0f) (btns=%zu)", x, y, g_nm_btns.size());
  } else {
    std::lock_guard<std::mutex> lk(g_nm_mu);
    for (auto &b : g_nm_btns) {
      if (b.id == hit) {
        flog("nmenu: tap id=%d at (%.0f,%.0f) rect=[%d..%d, %d..%d]", hit, x, y,
             b.x, b.x + b.w, b.y, b.y + b.h);
        break;
      }
    }
  }
  if (!hit) {
    if (x < g_nm_card_x || x > g_nm_card_x + g_nm_card_w || y < g_nm_card_y || y > g_nm_card_y + g_nm_card_h) {
      flog("nmenu: tap outside card (ignored)");
    }
    return;
  }
  flog("nmenu: tap id=%d", hit);
  switch (hit) {
    case 70: case 71: case 72: case 73: case 74: case 75: case 76: case 77: case 79: case 80: {
      int li = (hit <= 77) ? (hit - 70) : (hit == 79 ? 8 : 9);
      const int startIdx = g_local_page * 10;
      const int idx = startIdx + li;
      if (idx >= (int)g_local_tracks.size()) break;
      if (g_local_delete_mode.load()) {
        if (g_local_pending.load() != idx) {
          g_local_pending.store(idx);
          nm_rebuild(env);
          return;
        }
        const std::string p2 = g_local_tracks[(size_t)idx].second;
        g_local_pending.store(-1);
        if (std::remove(p2.c_str()) == 0) {
          flog("local: deleted %s", p2.c_str());
          scan_local_music();
          {
            const int cur0 = g_local_cur.load();
            if (cur0 >= 0) {
              if (idx < cur0) g_local_cur.store(cur0 - 1);
              else if (idx == cur0) {
                const int ns = (int)g_local_tracks.size();
                g_local_cur.store(ns > 0 ? std::min(idx, ns - 1) : -1);
              }
            }
          }
          while (g_local_page > 0 && g_local_page * 10 >= (int)g_local_tracks.size()) --g_local_page;
        } else {
          flog("local: delete failed %s", p2.c_str());
        }
        nm_rebuild(env);
        return;
      }
      play_local_track(idx);
      nm_rebuild(env);
      return;
    }
    case 78: g_local_page = 0; auto_import_music(); extract_zips_in_music_dir(); scan_local_music(); g_local_pending.store(-1); nm_rebuild(env); return;
    case 96: g_local_delete_mode.store(!g_local_delete_mode.load()); g_local_pending.store(-1); nm_rebuild(env); return;
    case 95: break;
    case 90: if (g_local_page > 0) --g_local_page; g_local_pending.store(-1); nm_rebuild(env); return;
    case 91: if ((g_local_page + 1) * 10 < (int)g_local_tracks.size()) ++g_local_page; g_local_pending.store(-1); nm_rebuild(env); return;
    case 60: case 61: case 62: case 63: case 64: {
      static const int catPage2[5] = {0, 1, 5, 3, 4};
      g_nm_page = catPage2[hit - 60];
      nm_rebuild(env);
      return;
    }
    case 1: on_play_pause({}, 0, 0.0f); break;
    case 2: case 3: {
      const int dir = (hit == 2) ? -1 : 1;
      const int lc = g_local_cur.load();
      if (lc >= 0 && !g_local_tracks.empty()) {
        const int n = (int)g_local_tracks.size();
        int nx = (lc + dir + n) % n;
        flog("local: %s -> idx=%d", dir < 0 ? "prev" : "next", nx);
        play_local_track(nx);
        nm_rebuild(env);
        return;
      }
      if (hit == 2) g_switch_req.store((g_song_idx.load() + kSongCount - 1) % kSongCount);
      else g_switch_req.store((g_song_idx.load() + 1) % kSongCount);
      break;
    }
    case 4: nm_close(env); return;
    case 5: g_volume.store(std::max(0, g_volume.load() - 10)); break;
    case 6: g_volume.store(std::min(100, g_volume.load() + 10)); break;
    case 7: on_toggle_lyrics({}, 0, 0.0f); break;
    case 8: g_lyric_random.store(!g_lyric_random.load()); break;
    case 30: g_show_trans.store(!g_show_trans.load()); break;
    case 32: break;
    case 58: g_wrap_enabled.store(!g_wrap_enabled.load()); break;
    case 137: {
      std::string path;
      const bool ok = ensure_shared_music_dir(path);
      const long long nowms = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count();
      if (ok) {
        g_fs_notice = "✅ 已创建音乐文件夹：" + path;
        set_notice("音乐文件夹已创建/就绪");
        flog("fs: ensure shared dir ok: %s", path.c_str());
        scan_local_music();
      } else {
        g_fs_notice = "❌ 创建音乐文件夹失败，请检查存储权限";
        set_notice("创建失败");
      }
      g_fs_notice_until = nowms + 6000;
      nm_rebuild(env);
      return;
    }
    case 130:
      g_online_lyrics.store(!g_online_lyrics.load());
      flog("online lyrics -> %d", (int)g_online_lyrics.load());
      break;
    case 132:
      g_show_cockpit.store(!g_show_cockpit.load());
      flog("cockpit lyrics -> %d", (int)g_show_cockpit.load());
      break;
    case 133: g_cockpit_scale.store(std::max(40, g_cockpit_scale.load() - 10)); flog("cockpit size %d", g_cockpit_scale.load()); break;
    case 134: g_cockpit_scale.store(100); break;
    case 135: g_cockpit_scale.store(std::min(220, g_cockpit_scale.load() + 10)); flog("cockpit size %d", g_cockpit_scale.load()); break;
    case 136:
      g_cockpit_left.store(!g_cockpit_left.load());
      flog("cockpit side -> %s", g_cockpit_left.load() ? "left" : "right");
      break;
    case 110: g_line_lead.store(std::max(0, g_line_lead.load() - 100)); flog("lead: %d", g_line_lead.load()); break;
    case 111: g_line_lead.store(260); flog("lead: reset"); break;
    case 112: g_line_lead.store(std::min(1000, g_line_lead.load() + 100)); flog("lead: %d", g_line_lead.load()); break;
    case 121: {
      JNIEnv *e2 = nullptr;
      if (g_vm) g_vm->GetEnv((void **)&e2, JNI_VERSION_1_6);
      if (e2 && g_overlay_activity) {
        resolve_shared_music_dir();
        const std::string path = g_shared_music.empty() ? (g_data_dir + "/music") : g_shared_music;
        jclass ctxCls = e2->FindClass("android/content/Context");
        jmethodID getSvc = ctxCls ? e2->GetMethodID(ctxCls, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;") : nullptr;
        jstring svcName = e2->NewStringUTF("clipboard");
        jobject cm = getSvc ? e2->CallObjectMethod(g_overlay_activity, getSvc, svcName) : nullptr;
        if (cm) {
          jclass cmCls = e2->FindClass("android/content/ClipboardManager");
          jmethodID setText = cmCls ? e2->GetMethodID(cmCls, "setText", "(Ljava/lang/CharSequence;)V") : nullptr;
          if (setText) {
            jstring js = e2->NewStringUTF(path.c_str());
            e2->CallVoidMethod(cm, setText, js);
            set_notice("音乐目录路径已复制到剪贴板");
            flog("clipboard: %s", path.c_str());
          }
        }
        if (e2->ExceptionCheck()) e2->ExceptionClear();
      }
      break;
    }
    case 40: g_lyric_scale.store(std::max(50, g_lyric_scale.load() - 10)); break;
    case 41: break;
    case 42: g_lyric_scale.store(std::min(200, g_lyric_scale.load() + 10)); break;
    case 43: {
      g_ball_scale.store(std::max(60, g_ball_scale.load() - 10));
      g_overlay_w = 144.0f * (float)g_ball_scale.load() / 100.0f;
      extern void overlay_resize(JNIEnv *env);
      overlay_resize(env);
      break;
    }
    case 44: break;
    case 45: {
      g_ball_scale.store(std::min(180, g_ball_scale.load() + 10));
      g_overlay_w = 144.0f * (float)g_ball_scale.load() / 100.0f;
      extern void overlay_resize(JNIEnv *env);
      overlay_resize(env);
      break;
    }
    case 92: case 93: case 94:
      g_lyric_linger.store(hit - 92);
      flog("lyric linger -> %d", hit - 92);
      break;
    case 97: case 98: case 99: g_play_mode.store(hit - 97); break;
    case 100: case 101: case 102: {
      int v = g_lyric_sync_ms.load();
      if (hit == 100) v -= 100;
      else if (hit == 102) v += 100;
      else v = 0;
      if (v < -10000) v = -10000;
      if (v > 10000) v = 10000;
      g_lyric_sync_ms.store(v);
      {
        std::lock_guard<std::mutex> lk(g_sync_mu);
        if (!g_cur_song_key.empty()) g_sync_map[g_cur_song_key] = v;
      }
      sync_save();
      flog("sync: %d ms (saved for '%s')", v, g_cur_song_key.c_str());
      break;
    }
    case 105: case 106: case 107: g_lyric_pos.store(hit - 105); break;
    case 108: case 109: g_glow_strong.store(hit == 109); break;
    case 86: case 87: case 88:
      g_lyric_spacing.store(hit - 86);
      flog("lyric spacing -> %d", hit - 86);
      break;
    case 85: {
      g_underwater_fx.store(!g_underwater_fx.load());
      JNIEnv *e5 = env ? env : ui_env();
      if (e5) apply_eq(e5);
      flog("uw fx -> %d", (int)g_underwater_fx.load());
      break;
    }
    case 81: case 82: case 83: case 84: {
      g_eq_preset.store(hit - 81);
      JNIEnv *e4 = env ? env : ui_env();
      if (e4) apply_eq(e4);
      flog("eq: preset set %d", hit - 81);
      break;
    }
    case 50:
      std::thread([] { login_bodian_start(); }).detach();
      flog("nmenu: bodian login start (bg)");
      break;
    case 51:
      nm_update(env);
      break;
    case 52: {
      { std::lock_guard<std::mutex> lk(g_login_mu); g_cookie.clear(); }
      remove((g_data_dir + "/cookies.txt").c_str());
      g_login_state.store(0);
      break;
    }
    default:
      if (hit >= 10 && hit <= 16) {
        g_lyric_style.store(hit - 10);
        g_preview_until.store(0);
      } else if (hit >= 20 && hit <= 26) {
        g_lyric_theme.store(hit - 20);
        g_preview_until.store(0);
      }
      break;
  }
  nm_update(env);
}

void toggle_menu() {
  static std::atomic<long long> last_click_ms{0};
  const long long now = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
  if (now - last_click_ms.load() < 400) return;
  last_click_ms.store(now);
  JNIEnv *env = ui_env();
  if (!env) return;
  if (g_nm_on.load()) nm_close(env);
  else nm_open(env);
}

void on_toggle_ball(std::string_view, int, float) { toggle_menu(); }

void on_close_menu(std::string_view, int, float) {
  g_menu_open.store(false);
  pl::modmenu::unregisterButton("dango.play");
  pl::modmenu::unregisterButton("dango.lyrics");
  pl::modmenu::unregisterButton("dango.close");
  flog("ball: menu closed by close button");
}

bool add_icon_button(const char *id, const char *label, const char *svg,
                     void (*cb)(std::string_view, int, float)) {
  pl::modmenu::ButtonInfo bi{};
  std::memset(&bi, 0, sizeof(bi));
  putString(bi.buttonId, id);
  putString(bi.moduleId, g_module_id);
  putString(bi.displayName, label);
  putString(bi.modId, "DangoProbe");
  putString(bi.label, label);
  bi.behavior = 0;
  bi.defaultVisible = 1;
  bi.stylePreset = 1;              // Accent：去掉键帽方框，做成圆球风格
  bi.normalBgColor = 0x00000000;
  bi.activeBgColor = 0x662F9E7F;
  bi.textColor = 0xFFFFFFFF;
  bi.activeTextColor = 0xFFFFFFFF;
  bi.widthScale = 1.6f;
  bi.heightScale = 1.6f;
  bi.iconFormat = 3;               // Svg
  bi.hideLabelWhenIconPresent = 1;
  auto *vec = reinterpret_cast<std::vector<unsigned char> *>(bi.iconData);
  new (vec) std::vector<unsigned char>((const unsigned char *)svg,
                                       (const unsigned char *)svg + std::strlen(svg));
  auto *vec2 = reinterpret_cast<std::vector<unsigned char> *>(bi.activeIconData);
  new (vec2) std::vector<unsigned char>();
  bi.onEvent = cb;
  const bool ok = pl::modmenu::registerButton(bi);
  flog("button %s -> %d", id, (int)ok);
  return ok;
}

void register_menu_buttons(bool open) {
  if (!open) {
    pl::modmenu::unregisterButton("dango.play");
    pl::modmenu::unregisterButton("dango.lyrics");
    pl::modmenu::unregisterButton("dango.close");
    return;
  }
  add_icon_button("dango.play", "Pause", g_paused.load() ? kSvgPlay : kSvgPause, on_play_pause);
  add_icon_button("dango.lyrics", "Lyrics", kSvgLyrics, on_toggle_lyrics);
  add_icon_button("dango.close", "Close", kSvgClose, on_close_menu);
}

void register_ball_button() {
  add_icon_button("dango.ball", "Dango", kSvgBall, on_toggle_ball);
}

void on_toggle_lyrics(std::string_view, int, float) {
  g_lyrics_on.store(!g_lyrics_on.load());
  flog("button: lyrics %s", g_lyrics_on.load() ? "on" : "off");
}

std::atomic<float> g_btn_x{0}, g_btn_y{0}, g_btn_w{0}, g_btn_h{0};

// ---- 悬浮球 + 图标菜单（用加载器按钮实现） --------------------------------
const char *kSvgBall =
    "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 64 64'>"
    "<defs><radialGradient id='g' cx='35%' cy='30%' r='75%'>"
    "<stop offset='0%' stop-color='#8FF0FF'/><stop offset='55%' stop-color='#2F9E7F'/>"
    "<stop offset='100%' stop-color='#123A32'/></radialGradient></defs>"
    "<circle cx='32' cy='32' r='29' fill='url(#g)' stroke='#0B1F1B' stroke-width='3'/>"
    "<path d='M38 18v20a8 8 0 1 1-4-6.9V22l-12 3v14a8 8 0 1 1-4-6.9V22z' fill='#E9FFFB' opacity='0.92'/>"
    "</svg>";
const char *kSvgPlay =
    "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 64 64'>"
    "<circle cx='32' cy='32' r='28' fill='#20332E' stroke='#7FE7FF' stroke-width='3'/>"
    "<path d='M26 20l20 12-20 12z' fill='#7FE7FF'/></svg>";
const char *kSvgPause =
    "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 64 64'>"
    "<circle cx='32' cy='32' r='28' fill='#20332E' stroke='#FFD166' stroke-width='3'/>"
    "<rect x='22' y='20' width='7' height='24' rx='2' fill='#FFD166'/>"
    "<rect x='35' y='20' width='7' height='24' rx='2' fill='#FFD166'/></svg>";
const char *kSvgLyrics =
    "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 64 64'>"
    "<circle cx='32' cy='32' r='28' fill='#20332E' stroke='#9AE6B4' stroke-width='3'/>"
    "<path d='M18 24h28M18 32h20M18 40h24' stroke='#9AE6B4' stroke-width='4' stroke-linecap='round'/></svg>";
const char *kSvgClose =
    "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 64 64'>"
    "<circle cx='32' cy='32' r='28' fill='#33202A' stroke='#FF7B9C' stroke-width='3'/>"
    "<path d='M24 24l16 16M40 24L24 40' stroke='#FF7B9C' stroke-width='5' stroke-linecap='round'/></svg>";

void on_play_pause(std::string_view, int, float) {
  if (!g_audio_started.load()) {
    // 若当前指向的本地文件已不存在（被删除/换目录），不要播旧文件
    if (!g_local_audio_path.empty() && access(g_local_audio_path.c_str(), R_OK) != 0) {
      g_local_audio_path.clear();
      g_stream_mode.store(false);
      flog("play: local path gone -> stream mode");
    }
    if (g_local_audio_path.empty() && !g_local_tracks.empty()) {
      const int idx0 = (g_local_cur.load() >= 0 && g_local_cur.load() < (int)g_local_tracks.size())
                       ? g_local_cur.load() : 0;
      play_local_track(idx0);
      return;
    }
    g_audio_cmd.store(2);   // 启动播放
    g_paused.store(false);
    g_paused_js.store(false);
    extern std::atomic<bool> g_audio_thread_alive;
    if (!g_audio_thread_alive.exchange(true)) {
      std::thread(audio_thread).detach();
    }
    flog("button: start");
    return;
  }
  const bool paused = g_paused.load();
  g_audio_cmd.store(paused ? 2 : 1);
  g_paused.store(!paused);
  flog("button: %s", paused ? "resume" : "pause");
}

bool on_touch(const pl::input::TouchEvent &ev) {
  static int logged = 0;
  if (logged < 5) { flog("touch action=%d id=%d x=%.1f y=%.1f", ev.action, ev.pointerId, ev.x, ev.y); ++logged; }
  const float bx = g_btn_x.load(), by = g_btn_y.load();
  const float bw = g_btn_w.load(), bh = g_btn_h.load();
  if (bw <= 0) return false;
  if (ev.action == 0 && ev.x >= bx && ev.x <= bx + bw && ev.y >= by && ev.y <= by + bh) {
    on_play_pause({}, 0, 0.0f);
    return true;
  }
  return false;
}

// ---- 网络（JNI java.net.URL） ----------------------------------------------


extern std::string g_jar;

std::vector<unsigned char> jni_http_get_bytes(const std::string &url) {
  std::vector<unsigned char> out;
  if (!g_vm) return out;
  JNIEnv *env = nullptr;
  bool attached = false;
  jint rc = g_vm->GetEnv((void **)&env, JNI_VERSION_1_6);
  if (rc == JNI_EDETACHED) {
    if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return out;
    attached = true;
  } else if (rc != JNI_OK) return out;
  auto done = [&]() { if (attached) g_vm->DetachCurrentThread(); };
  jclass urlCls = env->FindClass("java/net/URL");
  if (!urlCls) { env->ExceptionClear(); done(); return out; }
  jmethodID ctor = env->GetMethodID(urlCls, "<init>", "(Ljava/lang/String;)V");
  jobject u = env->NewObject(urlCls, ctor, env->NewStringUTF(url.c_str()));
  if (!u || env->ExceptionCheck()) { env->ExceptionClear(); done(); return out; }
  jmethodID openM = env->GetMethodID(urlCls, "openConnection", "()Ljava/net/URLConnection;");
  jobject conn = env->CallObjectMethod(u, openM);
  if (!conn || env->ExceptionCheck()) { env->ExceptionClear(); done(); return out; }
  jclass connCls = env->FindClass("java/net/URLConnection");
  jmethodID setH = env->GetMethodID(connCls, "setRequestProperty", "(Ljava/lang/String;Ljava/lang/String;)V");
  if (setH) {
    env->CallVoidMethod(conn, setH, env->NewStringUTF("User-Agent"),
                        env->NewStringUTF("Mozilla/5.0 (Linux; Android 14) AppleWebKit/537.36"));
    env->CallVoidMethod(conn, setH, env->NewStringUTF("Referer"), env->NewStringUTF("https://music.163.com/"));
  }
  jmethodID getIS = env->GetMethodID(connCls, "getInputStream", "()Ljava/io/InputStream;");
  jobject is = env->CallObjectMethod(conn, getIS);
  if (!is || env->ExceptionCheck()) { env->ExceptionClear(); done(); return out; }
  jclass isCls = env->FindClass("java/io/InputStream");
  jmethodID readM = env->GetMethodID(isCls, "read", "([B)I");
  jbyteArray jbuf = env->NewByteArray(16384);
  std::string tmp(16384, '\0');
  for (;;) {
    jint n = env->CallIntMethod(is, readM, jbuf);
    if (env->ExceptionCheck()) { env->ExceptionClear(); break; }
    if (n <= 0) break;
    env->GetByteArrayRegion(jbuf, 0, n, (jbyte *)&tmp[0]);
    out.insert(out.end(), tmp.begin(), tmp.begin() + n);
  }
  jmethodID closeM = env->GetMethodID(isCls, "close", "()V");
  if (closeM) env->CallVoidMethod(is, closeM);
  if (env->ExceptionCheck()) env->ExceptionClear();
  done();
  return out;
}

std::string jni_http_get(const std::string &url) {
  std::string out;
  if (!g_vm) return out;
  JNIEnv *env = nullptr;
  bool attached = false;
  jint rc = g_vm->GetEnv((void **)&env, JNI_VERSION_1_6);
  if (rc == JNI_EDETACHED) {
    if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return out;
    attached = true;
  } else if (rc != JNI_OK) {
    return out;
  }
  auto done = [&]() { if (attached) g_vm->DetachCurrentThread(); };
  jclass urlCls = env->FindClass("java/net/URL");
  if (!urlCls) { env->ExceptionClear(); done(); return out; }
  jmethodID ctor = env->GetMethodID(urlCls, "<init>", "(Ljava/lang/String;)V");
  jobject u = env->NewObject(urlCls, ctor, env->NewStringUTF(url.c_str()));
  if (!u || env->ExceptionCheck()) { env->ExceptionClear(); done(); return out; }
  jmethodID openM = env->GetMethodID(urlCls, "openConnection", "()Ljava/net/URLConnection;");
  jobject conn = env->CallObjectMethod(u, openM);
  if (!conn || env->ExceptionCheck()) { env->ExceptionClear(); done(); return out; }
  jclass connCls = env->FindClass("java/net/URLConnection");
  jmethodID setH = env->GetMethodID(connCls, "setRequestProperty", "(Ljava/lang/String;Ljava/lang/String;)V");
  env->CallVoidMethod(conn, setH, env->NewStringUTF("User-Agent"),
                      env->NewStringUTF("Mozilla/5.0 (Linux; Android 14; Pixel 7) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/124.0.0.0 Mobile Safari/537.36"));
  env->CallVoidMethod(conn, setH, env->NewStringUTF("Accept"), env->NewStringUTF("*/*"));
  env->CallVoidMethod(conn, setH, env->NewStringUTF("Accept-Language"), env->NewStringUTF("zh-CN,zh;q=0.9"));
  env->CallVoidMethod(conn, setH, env->NewStringUTF("Referer"), env->NewStringUTF(g_http_ref_override.empty() ? "https://music.163.com/" : g_http_ref_override.c_str()));
  if (!g_jar.empty()) env->CallVoidMethod(conn, setH, env->NewStringUTF("Cookie"), env->NewStringUTF(g_jar.c_str()));
  env->CallVoidMethod(conn, setH, env->NewStringUTF("Referer"), env->NewStringUTF(g_http_ref_override.empty() ? "https://music.163.com/" : g_http_ref_override.c_str()));
  {
    std::lock_guard<std::mutex> lk(g_login_mu);
    if (!g_cookie.empty()) env->CallVoidMethod(conn, setH, env->NewStringUTF("Cookie"), env->NewStringUTF(g_cookie.c_str()));
  }
  jmethodID getIS = env->GetMethodID(connCls, "getInputStream", "()Ljava/io/InputStream;");
  jobject is = env->CallObjectMethod(conn, getIS);
  if (!is || env->ExceptionCheck()) { env->ExceptionClear(); done(); return out; }
  jclass isCls = env->FindClass("java/io/InputStream");
  jmethodID readM = env->GetMethodID(isCls, "read", "([B)I");
  jbyteArray jbuf = env->NewByteArray(8192);
  std::string tmp(8192, '\0');
  for (;;) {
    jint n = env->CallIntMethod(is, readM, jbuf);
    if (env->ExceptionCheck()) { env->ExceptionClear(); break; }
    if (n <= 0) break;
    env->GetByteArrayRegion(jbuf, 0, n, (jbyte *)&tmp[0]);
    out.append(tmp.data(), (size_t)n);
    if (out.size() > 4 * 1024 * 1024) break;
  }
  done();
  return out;
}

std::string jni_http_get_h(const std::string &url, std::string *header_dump) {
  std::string out;
  if (!g_vm) return out;
  JNIEnv *env = nullptr;
  bool attached = false;
  jint rc = g_vm->GetEnv((void **)&env, JNI_VERSION_1_6);
  if (rc == JNI_EDETACHED) {
    if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return out;
    attached = true;
  } else if (rc != JNI_OK) {
    return out;
  }
  auto done = [&]() { if (attached) g_vm->DetachCurrentThread(); };
  jclass urlCls = env->FindClass("java/net/URL");
  if (!urlCls) { env->ExceptionClear(); done(); return out; }
  jmethodID ctor = env->GetMethodID(urlCls, "<init>", "(Ljava/lang/String;)V");
  jobject u = env->NewObject(urlCls, ctor, env->NewStringUTF(url.c_str()));
  if (!u || env->ExceptionCheck()) { env->ExceptionClear(); done(); return out; }
  jmethodID openM = env->GetMethodID(urlCls, "openConnection", "()Ljava/net/URLConnection;");
  jobject conn = env->CallObjectMethod(u, openM);
  if (!conn || env->ExceptionCheck()) { env->ExceptionClear(); done(); return out; }
  jclass connCls = env->FindClass("java/net/URLConnection");
  jmethodID setH = env->GetMethodID(connCls, "setRequestProperty", "(Ljava/lang/String;Ljava/lang/String;)V");
  env->CallVoidMethod(conn, setH, env->NewStringUTF("User-Agent"),
                      env->NewStringUTF("Mozilla/5.0 (Linux; Android 14; Pixel 7) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/124.0.0.0 Mobile Safari/537.36"));
  env->CallVoidMethod(conn, setH, env->NewStringUTF("Accept"), env->NewStringUTF("*/*"));
  env->CallVoidMethod(conn, setH, env->NewStringUTF("Accept-Language"), env->NewStringUTF("zh-CN,zh;q=0.9"));
  env->CallVoidMethod(conn, setH, env->NewStringUTF("Referer"), env->NewStringUTF("https://music.163.com/"));
  if (!g_jar.empty()) env->CallVoidMethod(conn, setH, env->NewStringUTF("Cookie"), env->NewStringUTF(g_jar.c_str()));
  env->CallVoidMethod(conn, setH, env->NewStringUTF("Referer"), env->NewStringUTF("https://music.163.com/"));
  {
    std::lock_guard<std::mutex> lk(g_login_mu);
    if (!g_cookie.empty()) env->CallVoidMethod(conn, setH, env->NewStringUTF("Cookie"), env->NewStringUTF(g_cookie.c_str()));
  }
  jmethodID getIS = env->GetMethodID(connCls, "getInputStream", "()Ljava/io/InputStream;");
  jobject is = env->CallObjectMethod(conn, getIS);
  if (!is || env->ExceptionCheck()) { env->ExceptionClear(); done(); return out; }
  // 读取响应头（Set-Cookie）
  if (header_dump) {
    jclass hcCls = env->FindClass("java/net/HttpURLConnection");
    jmethodID gfk = env->GetMethodID(hcCls, "getHeaderFieldKey", "(I)Ljava/lang/String;");
    jmethodID gfv = env->GetMethodID(hcCls, "getHeaderField", "(I)Ljava/lang/String;");
    for (int i = 0; gfk && gfv && i < 64; ++i) {
      jstring k = (jstring)env->CallObjectMethod(conn, gfk, i);
      jstring v = (jstring)env->CallObjectMethod(conn, gfv, i);
      if (!k || !v) { if (env->ExceptionCheck()) env->ExceptionClear(); continue; }
      const char *kc = env->GetStringUTFChars(k, nullptr);
      const char *vc = env->GetStringUTFChars(v, nullptr);
      if (kc && vc) {
        std::string key(kc), val(vc);
        if (key.find("Cookie") != std::string::npos || key.find("cookie") != std::string::npos) {
          header_dump->append(key).append(": ").append(val).append("\n");
        }
      }
      if (kc) env->ReleaseStringUTFChars(k, kc);
      if (vc) env->ReleaseStringUTFChars(v, vc);
      env->DeleteLocalRef(k); env->DeleteLocalRef(v);
    }
  }
  jclass isCls = env->FindClass("java/io/InputStream");
  jmethodID readM = env->GetMethodID(isCls, "read", "([B)I");
  jbyteArray jbuf = env->NewByteArray(8192);
  std::string tmp(8192, '\0');
  for (;;) {
    jint n = env->CallIntMethod(is, readM, jbuf);
    if (env->ExceptionCheck()) { env->ExceptionClear(); break; }
    if (n <= 0) break;
    env->GetByteArrayRegion(jbuf, 0, n, (jbyte *)&tmp[0]);
    out.append(tmp.data(), (size_t)n);
    if (out.size() > 4 * 1024 * 1024) break;
  }
  done();
  return out;
}

std::string json_unescape(const std::string &s) {
  std::string o;
  o.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    char c = s[i];
    if (c == '\\' && i + 1 < s.size()) {
      char n = s[++i];
      if (n == 'n') o += '\n';
      else if (n == 'r') o += '\r';
      else if (n == 't') o += '\t';
      else if (n == '"' || n == '\\' || n == '/') o += n;
      else if (n == 'u' && i + 4 < s.size()) { i += 4; o += '?'; }
      else o += n;
    } else {
      o += c;
    }
  }
  return o;
}

// ---- 逐字歌词（YRC）：固定数组，渲染线程只读，无锁无分配 ----
constexpr int kMaxYrcChars = 12000;
constexpr int kMaxYrcLines = 2048;
struct YrcLineInfo { int lineStart = 0; int off = 0; int cnt = 0; };
static int g_yrc_lineCnt = 0;
static int g_yrc_charCnt = 0;
static int32_t g_yrc_cs[kMaxYrcChars];   // 每字开始(ms)
static int32_t g_yrc_cd[kMaxYrcChars];   // 每字时长(ms)
static YrcLineInfo g_yrc_li[kMaxYrcLines];
static std::atomic<int> g_yrc_ready{0};


struct LrcLine { int ms; std::string text; };
std::vector<LrcLine> g_lrc;
std::mutex g_lrc_mu;

std::string fetch_netease_lyric(long long id, std::string *trans_out, int session = -1) {
  const std::string url = "https://music.163.com/api/song/lyric?id=" + std::to_string(id) +
                          "&lv=-1&kv=-1&tv=-1&yv=-1&ytv=-1";
  std::string js = jni_http_get(url);
  if (js.empty()) { flog("net: lyric fetch failed"); return {}; }
  if (session >= 0 && session != g_song_serial.load()) { flog("net: stale lyric dropped id=%lld", id); return {}; }
  auto p = js.find("\"lyric\":\"");
  if (p == std::string::npos) { flog("net: lyric field missing (%zu bytes)", js.size()); return {}; }
  p += 9;
  std::string raw;
  for (size_t i = p; i < js.size(); ++i) {
    char c = js[i];
    if (c == '\\' && i + 1 < js.size()) { raw += c; raw += js[++i]; continue; }
    if (c == '"') break;
    raw += c;
  }
  std::string txt = json_unescape(raw);
  flog("net: lyric %zu chars", txt.size());
  {
    if (session >= 0 && session != g_song_serial.load()) { flog("net: stale yrc dropped id=%lld", id); return {}; }
    auto yp = js.find("\"yrc\"");
    if (yp != std::string::npos) {
      auto lp2 = js.find("\"lyric\":\"", yp);
      if (lp2 != std::string::npos) {
        lp2 += 9;
        std::string yr;
        for (size_t i = lp2; i < js.size(); ++i) {
          char c = js[i];
          if (c == '\\' && i + 1 < js.size()) { yr += c; yr += js[++i]; continue; }
          if (c == '"') break;
          yr += c;
        }
        std::string ytext = json_unescape(yr);
        if (ytext.size() > 32) {
          g_yrc_ready.store(0);
          int lineCnt = 0, charCnt = 0;
          std::vector<std::pair<int, std::string>> ylrc_lines;
          size_t ypos = 0;
          while (ypos < ytext.size() && lineCnt < kMaxYrcLines) {
            size_t ynl = ytext.find('\n', ypos);
            std::string ys = (ynl == std::string::npos) ? ytext.substr(ypos) : ytext.substr(ypos, ynl - ypos);
            ypos = (ynl == std::string::npos) ? ytext.size() : ynl + 1;
            while (!ys.empty() && (ys.back() == '\r' || ys.back() == ' ')) ys.pop_back();
            if (ys.size() < 6 || ys[0] != '[') continue;
            const size_t yrb = ys.find(']');
            if (yrb == std::string::npos) continue;
            int yls = 0;
            if (sscanf(ys.c_str() + 1, "%d", &yls) != 1) continue;
            const int yoff = charCnt;
            size_t yi = yrb + 1;
            while (yi < ys.size() && charCnt < kMaxYrcChars) {
              if (ys[yi] != '(') { ++yi; continue; }
              const size_t yre = ys.find(')', yi);
              if (yre == std::string::npos) break;
              int ywt = 0, ywd = 0;
              if (sscanf(ys.c_str() + yi + 1, "%d,%d", &ywt, &ywd) >= 1) {
                size_t yj = yre + 1;
                int ynch = 0;
                for (; yj < ys.size() && ys[yj] != '('; ++yj)
                  if (((unsigned char)ys[yj] & 0xC0) != 0x80) ++ynch;
                if (ynch > 0) {
                  const float yper = std::fmax(1.0f, (float)ywd / (float)ynch);
                  for (int yk = 0; yk < ynch && charCnt < kMaxYrcChars; ++yk) {
                    g_yrc_cs[charCnt] = ywt + (int)(yper * (float)yk);
                    g_yrc_cd[charCnt] = (int)yper;
                    ++charCnt;
                  }
                }
                yi = yj;
              } else yi = yre + 1;
            }
            if (charCnt > yoff) {
              g_yrc_li[lineCnt].lineStart = yls;
              g_yrc_li[lineCnt].off = yoff;
              g_yrc_li[lineCnt].cnt = charCnt - yoff;
              ++lineCnt;
              // 提取该行纯文本（去掉 (start,dur,0) 标签），用 YRC 自己的行时间重建 LRC
              std::string ytxt;
              for (size_t k = yrb + 1; k < ys.size();) {
                if (ys[k] == '(') {
                  const size_t ye = ys.find(')', k);
                  if (ye == std::string::npos) break;
                  k = ye + 1;
                  continue;
                }
                ytxt += ys[k++];
              }
              while (!ytxt.empty() && (ytxt.back() == '\r' || ytxt.back() == ' ')) ytxt.pop_back();
              if (!ytxt.empty()) ylrc_lines.push_back({yls, ytxt});
            }
          }
          g_yrc_lineCnt = lineCnt;
          g_yrc_charCnt = charCnt;
          g_yrc_ready.store(lineCnt > 0 ? 1 : 0);
          flog("yrc: %d lines, %d chars", lineCnt, charCnt);
          if (lineCnt > 0 && ylrc_lines.size() >= 3) {
            // NetEase 的 LRC 行时间偶尔和 YRC 逐字时间对不上（例如 Letting Go 的 That's why / I'm letting go），
            // 有逐字数据时以 YRC 的行时间/文本为准，行切换、淡出、逐字高亮就完全一致
            std::vector<LrcLine> nl;
            nl.reserve(ylrc_lines.size());
            for (auto &yl : ylrc_lines) nl.push_back({yl.first, yl.second});
            { std::lock_guard<std::mutex> lk(g_lrc_mu); g_lrc.swap(nl); }
            g_lyric_blank.store(g_lrc.empty());
            flog("yrc: rebuilt lrc lines from yrc: %zu", g_lrc.size());
          }
        }
      }
    }
  }
  if (trans_out) {
    trans_out->clear();
    auto tp = js.find("\"tlyric\"");
    if (tp != std::string::npos) {
      auto lp = js.find("\"lyric\":\"", tp);
      if (lp != std::string::npos) {
        lp += 9;
        std::string traw;
        for (size_t i = lp; i < js.size(); ++i) {
          char c = js[i];
          if (c == '\\' && i + 1 < js.size()) { traw += c; traw += js[++i]; continue; }
          if (c == '"') break;
          traw += c;
        }
        *trans_out = json_unescape(traw);
        flog("net: translation %zu chars", trans_out->size());
      }
    }
  }
  return txt;
}


// ---- 网易云扫码登录 --------------------------------------------------------
std::atomic<int> g_login_state{0};   // 0 未登录 1 等待扫码 2 已扫描待确认 3 已登录 4 过期/失败
std::atomic<bool> g_login_busy{false};
std::mutex g_login_mu;
std::string g_cookie, g_nick, g_qr_payload;
std::string g_jar;   // 登录流程 cookie（NMTID 等）
std::string g_qr_matrix;
int g_qr_size = 0;

std::string json_str_field(const std::string &js, const std::string &key) {
  const std::string pat = "\"" + key + "\":\"";
  auto p = js.find(pat);
  if (p == std::string::npos) return {};
  p += pat.size();
  std::string raw;
  for (size_t i = p; i < js.size(); ++i) {
    char c = js[i];
    if (c == '\\' && i + 1 < js.size()) { raw += c; raw += js[++i]; continue; }
    if (c == '"') break;
    raw += c;
  }
  return json_unescape(raw);
}

int json_int_field(const std::string &js, const std::string &key) {
  const std::string pat = "\"" + key + "\":";
  auto p = js.find(pat);
  if (p == std::string::npos) return -1;
  p += pat.size();
  int v = 0;
  while (p < js.size() && (js[p] < '0' || js[p] > '9')) { if (js[p] == '-') break; ++p; }
  bool neg = false;
  if (p < js.size() && js[p] == '-') { neg = true; ++p; }
  while (p < js.size() && js[p] >= '0' && js[p] <= '9') { v = v * 10 + (js[p] - '0'); ++p; }
  return neg ? -v : v;
}

long long json_ll_field(const std::string &js, const std::string &key) {
  const std::string pat = "\"" + key + "\":";
  auto p = js.find(pat);
  if (p == std::string::npos) return -1;
  p += pat.size();
  long long v = 0;
  while (p < js.size() && (js[p] < '0' || js[p] > '9')) { if (js[p] == '-') break; ++p; }
  bool neg = false;
  if (p < js.size() && js[p] == '-') { neg = true; ++p; }
  while (p < js.size() && js[p] >= '0' && js[p] <= '9') { v = v * 10 + (js[p] - '0'); ++p; }
  return neg ? -v : v;
}

void save_cookie() {}


void build_qr() {}




void login_start() {}


void login_load_cookie() {}


void parse_lrc_text(const std::string &all);
void parse_trans_text(const std::string &all);

void audio_thread_once();
extern jobject g_mp_global;
extern jobject g_eq_obj;
extern int g_audio_session;
extern std::atomic<int> g_stereo_fx;
void apply_stereo(JNIEnv *env);
extern std::atomic<int> g_eq_preset;
void apply_eq(JNIEnv *env);
std::atomic<bool> g_audio_thread_alive{false};
jobject g_virt_obj = nullptr;
void apply_stereo(JNIEnv *env) {
  if (!env || g_audio_session <= 0) return;
  if (!g_virt_obj) {
    jclass vc = env->FindClass("android/media/audiofx/Virtualizer");
    jmethodID ctor = vc ? env->GetMethodID(vc, "<init>", "(II)V") : nullptr;
    jobject v = ctor ? env->NewObject(vc, ctor, (jint)g_audio_session, 0) : nullptr;
    if (!v) { if (env->ExceptionCheck()) env->ExceptionClear(); flog("stereo: create failed"); return; }
    g_virt_obj = env->NewGlobalRef(v);
  }
  jclass vc2 = env->FindClass("android/media/audiofx/Virtualizer");
  jmethodID setEn = vc2 ? env->GetMethodID(vc2, "setEnabled", "(Z)I") : nullptr;
  jmethodID setStr = vc2 ? env->GetMethodID(vc2, "setStrength", "(S)I") : nullptr;
  if (!setEn) { env->ExceptionClear(); return; }
  const bool on = g_stereo_fx.load() != 0;
  env->CallIntMethod(g_virt_obj, setEn, on ? JNI_TRUE : JNI_FALSE);
  if (on && setStr) env->CallIntMethod(g_virt_obj, setStr, (jshort)800);
  if (env->ExceptionCheck()) env->ExceptionClear();
  flog("stereo: fx=%d", (int)on);
}

void apply_eq(JNIEnv *env) {
  if (!env || g_audio_session <= 0) return;
  const bool uw = g_underwater_fx.load();
  const int preset = g_eq_preset.load();
  if (!g_eq_obj) {
    jclass eqCls = env->FindClass("android/media/audiofx/Equalizer");
    jmethodID ctor = eqCls ? env->GetMethodID(eqCls, "<init>", "(II)V") : nullptr;
    jobject eq = ctor ? env->NewObject(eqCls, ctor, (jint)g_audio_session, 0) : nullptr;
    if (!eq) { if (env->ExceptionCheck()) env->ExceptionClear(); flog("eq: create failed"); return; }
    g_eq_obj = env->NewGlobalRef(eq);
  }
  jclass eqCls = env->FindClass("android/media/audiofx/Equalizer");
  jmethodID setEn = eqCls ? env->GetMethodID(eqCls, "setEnabled", "(Z)I") : nullptr;
  jmethodID getBands = eqCls ? env->GetMethodID(eqCls, "getNumberOfBands", "()S") : nullptr;
  jmethodID getBandFreq = eqCls ? env->GetMethodID(eqCls, "getCenterFreq", "(S)I") : nullptr;
  jmethodID setLevel = eqCls ? env->GetMethodID(eqCls, "setBandLevel", "(SS)I") : nullptr;
  if (!setEn || !getBands || !getBandFreq || !setLevel) { env->ExceptionClear(); return; }
  env->CallIntMethod(g_eq_obj, setEn, (preset > 0 || uw) ? JNI_TRUE : JNI_FALSE);
  if (preset <= 0 && !uw) { if (env->ExceptionCheck()) env->ExceptionClear(); return; }
  const jshort nb = env->CallShortMethod(g_eq_obj, getBands);
  for (jshort b = 0; b < nb; ++b) {
    const jint freq = env->CallIntMethod(g_eq_obj, getBandFreq, b);
    jshort level = 0;
    if (uw) {
      // 水下：高频大幅压低 + 低频略增，模拟闷声
      if (freq >= 3000) level = -1500;
      else if (freq >= 1000) level = -600;
      else if (freq < 300) level = 300;
    } else if (preset == 1) {           // 低音
      if (freq < 300) level = 1000;
      else if (freq < 1000) level = 400;
    } else if (preset == 2) {    // 流行
      if (freq < 300) level = 500;
      else if (freq < 2000) level = 300;
      else if (freq < 8000) level = 500;
    } else if (preset == 3) {    // 人声
      if (freq >= 300 && freq < 3400) level = 800;
      else if (freq >= 3400 && freq < 8000) level = 300;
    }
    env->CallIntMethod(g_eq_obj, setLevel, b, level);
  }
  if (env->ExceptionCheck()) env->ExceptionClear();
  if (g_mp_global) {
    jclass mpCls = env->FindClass("android/media/MediaPlayer");
    jmethodID setVol = mpCls ? env->GetMethodID(mpCls, "setVolume", "(FF)V") : nullptr;
    if (setVol) {
      const float v = uw ? (float)g_volume.load() / 100.0f * 0.55f : (float)g_volume.load() / 100.0f;
      env->CallVoidMethod(g_mp_global, setVol, v, v);
      if (env->ExceptionCheck()) env->ExceptionClear();
    }
  }
  flog("eq: preset=%d uw=%d bands=%d", preset, (int)uw, (int)nb);
}

void audio_thread() {
  g_audio_thread_alive.store(true);
  struct Cleanup { ~Cleanup() { g_audio_thread_alive.store(false); } } cleanup;
  while (g_running.load()) {
    audio_thread_once();
    if (g_running.load() && g_switch_req.load() < 0) break;
    if (g_switch_req.load() >= 0) {
      const int nx = g_switch_req.exchange(-1);
      if (nx >= 0 && nx < kSongCount) {
        g_song_idx.store(nx);
        g_paused.store(false);
        g_audio_started.store(false);
        g_pos_ms.store(0);
        g_audio_cmd.store(2);   // 切歌后自动开始播放（不需要再点播放）
      }
    }
  }
}

void audio_thread_once() {
  // 改为手动播放：等用户点菜单里的播放按钮（g_audio_cmd==2），最多等 600 秒
  bool got_cmd = false;
  for (int i = 0; i < 6000 && g_running.load(); ++i) {
    if (g_audio_cmd.load() == 2) { got_cmd = true; break; }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  if (!g_running.load()) return;
  if (!got_cmd) { flog("audio: idle timeout, thread exit"); return; }
  g_audio_cmd.store(0);
  g_switch_req.store(-1);   // 已在播放请求的歌，清掉残留切歌请求（避免刚播就重启一次）
  JNIEnv *env = nullptr;
  if (!g_vm || g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK) {
    flog("audio: attach failed");
    return;
  }
  jclass cls = env->FindClass("android/media/MediaPlayer");
  if (!cls) { flog("audio: MediaPlayer class missing"); g_vm->DetachCurrentThread(); return; }
  jmethodID ctor = env->GetMethodID(cls, "<init>", "()V");
  jobject mp = env->NewObject(cls, ctor);
  if (!mp) { flog("audio: NewObject failed"); env->ExceptionClear(); g_vm->DetachCurrentThread(); return; }
  std::string path = g_data_dir + "/song.flac";
  std::string src_url;
  bool use_stream = false;   // 在线播放已停用
  if (!use_stream && !g_local_audio_path.empty()) path = g_local_audio_path;
  if (!use_stream && (path.empty() || access(path.c_str(), R_OK) != 0)) {
    flog("audio: local file missing (%s) -> exit", path.c_str());
    g_audio_started.store(false);
    g_vm->DetachCurrentThread();
    return;
  }
  if (g_song_idx.load() >= 0 && g_song_idx.load() < kSongCount) g_song_id.store(kSongs[g_song_idx.load()].id);
  if (use_stream) {
    g_lyric_reset.store(true);   // 仅在线播放时重置歌词（本地歌词已由 play_local_* 先清空）
    if (g_song_idx.load() >= 0 && g_song_idx.load() < kSongCount) {
      set_now_title(std::string(kSongs[g_song_idx.load()].name) + " - " + kSongs[g_song_idx.load()].artist);
      sync_set_song("id:" + std::to_string(g_song_id.load()));
    }
    src_url = "https://music.163.com/song/media/outer/url?id=" + std::to_string(g_song_id.load()) + ".mp3";
    std::string trans;
    std::string lyr = g_online_lyrics.load() ? fetch_netease_lyric(g_song_id.load(), &trans) : std::string();
    if (!lyr.empty() && g_yrc_ready.load() != 1) parse_lrc_text(lyr);   // YRC 已重建行时保留 YRC 行时间
    if (!trans.empty()) parse_trans_text(trans);
    path = src_url;
  }
  env->CallVoidMethod(mp, env->GetMethodID(cls, "setDataSource", "(Ljava/lang/String;)V"),
                      env->NewStringUTF(path.c_str()));
  bool ok = true;
  if (env->ExceptionCheck()) { env->ExceptionClear(); flog("audio: setDataSource failed %s", path.c_str()); ok = false; }
  if (ok) {
    env->CallVoidMethod(mp, env->GetMethodID(cls, "prepare", "()V"));
    if (env->ExceptionCheck()) { env->ExceptionClear(); flog("audio: prepare failed"); ok = false; }
  }
  if (ok) {
    env->CallVoidMethod(mp, env->GetMethodID(cls, "setVolume", "(FF)V"),
                        (float)(g_volume.load() / 100.0), (float)(g_volume.load() / 100.0));
    env->CallVoidMethod(mp, env->GetMethodID(cls, "start", "()V"));
    if (env->ExceptionCheck()) { env->ExceptionClear(); flog("audio: start failed"); ok = false; }
    if (ok) {
      jmethodID gas = env->GetMethodID(cls, "getAudioSessionId", "()I");
      if (gas) {
        g_audio_session = env->CallIntMethod(mp, gas);
        if (env->ExceptionCheck()) env->ExceptionClear();
        if (g_mp_global) env->DeleteGlobalRef(g_mp_global);
        g_mp_global = env->NewGlobalRef(mp);
        // 新的 MediaPlayer 有新的 audioSession：重建 Equalizer，否则 EQ 只在第一首生效
        if (g_eq_obj) {
          jclass eqOld = env->FindClass("android/media/audiofx/Equalizer");
          jmethodID rel = eqOld ? env->GetMethodID(eqOld, "release", "()V") : nullptr;
          if (rel) env->CallVoidMethod(g_eq_obj, rel);
          if (env->ExceptionCheck()) env->ExceptionClear();
          env->DeleteGlobalRef(g_eq_obj);
          g_eq_obj = nullptr;
        }
        // 音频特效（EQ/Virtualizer）在本机被系统拒绝，跳过创建
        if (false) apply_eq(env);
        if (g_virt_obj) {
          jclass vcls = env->FindClass("android/media/audiofx/Virtualizer");
          jmethodID relv = vcls ? env->GetMethodID(vcls, "release", "()V") : nullptr;
          if (relv) env->CallVoidMethod(g_virt_obj, relv);
          if (env->ExceptionCheck()) env->ExceptionClear();
          env->DeleteGlobalRef(g_virt_obj);
          g_virt_obj = nullptr;
        }
        flog("audio: session=%d (effects unsupported by device)", g_audio_session);
      }
    }
  }
  if (!ok) {
    env->CallVoidMethod(mp, env->GetMethodID(cls, "release", "()V"));
    g_vm->DetachCurrentThread();
    return;
  }
  jmethodID getPos = env->GetMethodID(cls, "getCurrentPosition", "()I");
  jmethodID isPlayingM = env->GetMethodID(cls, "isPlaying", "()Z");
  jmethodID getDur = env->GetMethodID(cls, "getDuration", "()I");
  jmethodID mPause = env->GetMethodID(cls, "pause", "()V");
  jmethodID mStart = env->GetMethodID(cls, "start", "()V");
  g_dur_ms.store(env->CallIntMethod(mp, getDur));
  g_audio_started.store(true);
  flog("audio: playing %s dur=%d ms", path.c_str(), g_dur_ms.load());
  int not_playing = 0, stalled = 0, last_p2 = -1, grace = 0;
  while (g_running.load(std::memory_order_relaxed)) {
    const int cmd = g_audio_cmd.exchange(0);
    if (cmd != 0) grace = 6;   // 暂停/恢复后给 720ms 宽限
    if (cmd == 1) {
      env->CallVoidMethod(mp, mPause);
      g_paused.store(true);
      flog("audio: paused");
    } else if (cmd == 2) {
      env->CallVoidMethod(mp, mStart);
      g_paused.store(false);
      flog("audio: resumed");
    }
    int sk = g_seek_req.exchange(-1);
    if (sk >= 0) {
      grace = 6;
      env->CallVoidMethod(mp, env->GetMethodID(cls, "seekTo", "(I)V"), sk);
      if (env->ExceptionCheck()) env->ExceptionClear();
    }
    int vol = g_volume.load();
    static int last_vol = -1;
    if (vol != last_vol) {
      last_vol = vol;
      env->CallVoidMethod(mp, env->GetMethodID(cls, "setVolume", "(FF)V"),
                          (float)(vol / 100.0), (float)(vol / 100.0));
    }
    if (g_switch_req.load() >= 0) break;
    const int p2 = env->CallIntMethod(mp, getPos);
    g_pos_sample_mono.store(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    g_pos_ms.store(p2);
    const int dur2 = g_dur_ms.load();
    bool finished = false;
    if (grace > 0) --grace;
    if (!g_paused.load()) {
      // 1) 位置到达结尾附近
      if (dur2 > 0 && p2 >= dur2 - 250) finished = true;
      // 2) MediaPlayer 已停止播放（某些文件实际比报告的时长短，位置永远到不了 dur-250）
      if (!finished && isPlayingM && grace <= 0) {
        const bool playingNow = (env->CallBooleanMethod(mp, isPlayingM) == JNI_TRUE);
        if (env->ExceptionCheck()) env->ExceptionClear();
        if (!playingNow) { ++not_playing; if (not_playing >= 3 && p2 > 0) finished = true; }
        else not_playing = 0;
      }
      // 3) 位置长时间不动（保险）
      if (!finished && grace <= 0) {
        if (p2 == last_p2) { ++stalled; if (stalled >= 12) finished = true; }
        else { stalled = 0; last_p2 = p2; }
      }
    } else {
      not_playing = 0; stalled = 0; last_p2 = p2;
    }
    if (finished) {
      flog("audio: finished (%d/%d, isPlaying=%d)", p2, dur2, not_playing);
      g_audio_finished.store(true);
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
  }
  env->CallVoidMethod(mp, env->GetMethodID(cls, "release", "()V"));
  g_vm->DetachCurrentThread();
  flog("audio: released");
}

// ---- LRC ------------------------------------------------------------------

static int lrc_time_ms(const std::string &ts) {
  const size_t colon = ts.find(':');
  if (colon == std::string::npos) return -1;
  int mm = 0, ss = 0;
  if (sscanf(ts.c_str(), "%d:%d", &mm, &ss) != 2) return -1;
  int ms = 0;
  const char *p = ts.c_str() + colon + 1;
  const char *dot = strchr(p, '.');
  if (dot) {
    const char *f = dot + 1;
    int digits = 0, val = 0;
    while (f[digits] >= '0' && f[digits] <= '9' && digits < 6) { val = val * 10 + (f[digits] - '0'); ++digits; }
    if (digits == 1) ms = val * 100;
    else if (digits == 2) ms = val * 10;
    else if (digits >= 3) ms = val / (digits == 3 ? 1 : (digits == 4 ? 10 : 100));
  }
  return mm * 60000 + ss * 1000 + ms;
}

void parse_lrc_text(const std::string &all) {
  // 第一遍：统计“同时间戳出现两次”的行数，判断是否双语歌词
  int dupPairs = 0, totalLines = 0, lastMs = -1;
  {
    size_t p0 = 0;
    while (p0 < all.size()) {
      size_t nl0 = all.find('\n', p0);
      std::string s0 = (nl0 == std::string::npos) ? all.substr(p0) : all.substr(p0, nl0 - p0);
      p0 = (nl0 == std::string::npos) ? all.size() : nl0 + 1;
      while (!s0.empty() && s0.back() == '\r') s0.pop_back();
      if (s0.size() < 10 || s0[0] != '[') continue;
      auto cl0 = s0.find(']');
      if (cl0 == std::string::npos) continue;
      const int abs0 = lrc_time_ms(s0.substr(1, cl0 - 1));
      if (abs0 < 0) continue;
      std::string t0 = s0.substr(cl0 + 1);
      if (!t0.empty() && t0[0] == ' ') t0.erase(0, 1);
      if (t0.empty()) continue;
      if (abs0 == lastMs) ++dupPairs;
      else ++totalLines;
      lastMs = abs0;
    }
  }
  // 只有同时间戳比例够高(>=25%)才认定为“原文+翻译”双语格式
  const bool bilingual = (totalLines > 0 && dupPairs * 4 >= totalLines);

  std::vector<LrcLine> outLrc;
  g_lrc.clear();
  std::vector<std::pair<int, std::string>> fileTrans;
  size_t pos = 0;
  while (pos < all.size()) {
    size_t nl = all.find('\n', pos);
    std::string s = (nl == std::string::npos) ? all.substr(pos) : all.substr(pos, nl - pos);
    pos = (nl == std::string::npos) ? all.size() : nl + 1;
    while (!s.empty() && (s.back() == '\r')) s.pop_back();
    if (s.size() < 10 || s[0] != '[') continue;
    auto close = s.find(']');
    if (close == std::string::npos) continue;
    std::string ts = s.substr(1, close - 1);
    const int msAbs = lrc_time_ms(ts);
    if (msAbs < 0) continue;
    std::string text = s.substr(close + 1);
    if (!text.empty() && text[0] == ' ') text.erase(0, 1);
    if (text.empty()) {
      // 空时间戳行 = 间奏/空白标记，保留下来用于清空歌词
      outLrc.push_back({msAbs, ""});
      continue;
    }
    // 双语 LRC：同一时间戳的第二行当作翻译
    if (bilingual && !outLrc.empty() && outLrc.back().ms == msAbs && outLrc.back().text != text) {
      fileTrans.push_back({msAbs, text});
      continue;
    }
    outLrc.push_back({msAbs, text});
  }
  {
    std::lock_guard<std::mutex> lk(g_lrc_mu);
    g_lrc.swap(outLrc);
  }
  // 按这首歌自身的行间隔估算“每字演唱时长”（自适应，比固定值准）
  {
    std::vector<float> samples;
    std::lock_guard<std::mutex> lk(g_lrc_mu);
    for (size_t i = 0; i + 1 < g_lrc.size(); ++i) {
      const int gap = g_lrc[i + 1].ms - g_lrc[i].ms;
      size_t chars_n = 0;
      for (unsigned char ch : g_lrc[i].text) if ((ch & 0xC0) != 0x80) ++chars_n;
      if (gap < 800 || gap > 8000 || chars_n < 3 || chars_n > 24) continue;
      samples.push_back((float)gap / (float)chars_n);
    }
    if (samples.size() >= 6) {
      std::sort(samples.begin(), samples.end());
      float med = samples[samples.size() / 2];
      if (med < 180.0f) med = 180.0f;
      if (med > 750.0f) med = 750.0f;
      g_pace_ms.store((int)med);
      flog("lrc: pace=%d ms/char (samples=%zu)", (int)med, samples.size());
    }
  }
  g_lyric_blank.store(g_lrc.empty());
  if (!fileTrans.empty()) {
    std::lock_guard<std::mutex> lk(g_trans_mu);
    g_trans_lines = std::move(fileTrans);
    flog("lrc: %zu bilingual translation lines", g_trans_lines.size());
  }
  flog("lrc: parsed %zu lines (bilingual=%d dup=%d)", g_lrc.size(), (int)bilingual, dupPairs);
}

void parse_trans_text(const std::string &all) {
  std::vector<std::pair<int, std::string>> out;
  size_t pos = 0;
  while (pos < all.size()) {
    size_t nl = all.find('\n', pos);
    std::string s = (nl == std::string::npos) ? all.substr(pos) : all.substr(pos, nl - pos);
    pos = (nl == std::string::npos) ? all.size() : nl + 1;
    while (!s.empty() && s.back() == '\r') s.pop_back();
    if (s.size() < 10 || s[0] != '[') continue;
    auto close = s.find(']');
    if (close == std::string::npos) continue;
    std::string ts = s.substr(1, close - 1);
    const int tms = lrc_time_ms(ts);
    if (tms < 0) continue;
    std::string text = s.substr(close + 1);
    if (!text.empty() && text[0] == ' ') text.erase(0, 1);
    if (text.empty()) continue;
    if (text == "//" || text.find("TME享有") != std::string::npos ||
        text.find("本翻译作品") != std::string::npos || text.find("著作权") != std::string::npos) continue;
    out.push_back({tms, text});
  }
  // 翻译行必须和歌词行时间对得上；对不上的（接口给了别的歌/错位的翻译）直接丢弃
  {
    std::lock_guard<std::mutex> lk(g_lrc_mu);
    if (!out.empty() && g_lrc.size() >= 4) {
      int matched = 0;
      for (auto &tr : out) {
        for (auto &ln : g_lrc) {
          if (std::abs(tr.first - ln.ms) <= 500) { ++matched; break; }
        }
      }
      if (matched * 100 < (int)out.size() * 60) {
        flog("trans: ignored %zu lines (%d aligned with lyrics)", out.size(), matched);
        out.clear();
      }
    }
  }
  {
    std::lock_guard<std::mutex> lk(g_trans_mu);
    g_trans_lines.swap(out);
  }
  flog("trans: parsed %zu lines", g_trans_lines.size());
}

void load_lrc() {
  std::string p = g_data_dir + "/lyrics.lrc";
  FILE *f = fopen(p.c_str(), "rb");
  if (!f) { flog("lrc: not found %s", p.c_str()); return; }
  std::string all;
  char buf[2048];
  while (fgets(buf, sizeof(buf), f)) all += buf;
  fclose(f);
  parse_lrc_text(all);
}

size_t lrc_index_nolock(int pos_ms) {
  if (g_lrc.empty()) return (size_t)-1;
  if (pos_ms < g_lrc[0].ms) return (size_t)-1;   // 前奏阶段不提前显示第一句
  size_t lo = 0, hi = g_lrc.size();
  while (lo < hi) {
    size_t mid = (lo + hi) / 2;
    if (g_lrc[mid].ms <= pos_ms) lo = mid + 1; else hi = mid;
  }
  return lo == 0 ? 0 : lo - 1;
}

size_t lrc_index(int pos_ms) {
  std::lock_guard<std::mutex> lk(g_lrc_mu);
  return lrc_index_nolock(pos_ms);
}

// ---- HUD ------------------------------------------------------------------
pl::modmenu::DrawCommand rect(float x, float y, float w, float h, uint32_t c) {
  pl::modmenu::DrawCommand d{}; d.type = 3; d.x = x; d.y = y; d.w = w; d.h = h; d.color = c; return d;
}
pl::modmenu::DrawCommand text(std::string_view s, float x, float y, float sz, uint32_t c) {
  pl::modmenu::DrawCommand d{}; d.type = 0; d.x = x; d.y = y; d.size = sz; d.color = c;
  putString(d.text, s); putString(d.fontId, g_font_id); putString(d.imageId, ""); return d;
}

// 前向声明（定义在本文件更后面）
struct MapRange;
MapRange find_range_raw(uintptr_t);
extern "C" void probe_stub_0();
extern "C" void probe_stub_1();
extern "C" void probe_stub_2();
extern "C" void probe_stub_3();
extern "C" void probe_stub_4();
extern "C" void probe_stub_5();
extern "C" void probe_stub_6();
extern "C" void probe_stub_7();
MapRange find_range(uintptr_t);

std::atomic<uintptr_t> g_router{0};
std::atomic<bool> g_matcher_hooked{false};

// 路由安装函数（66.1 @ 0x9f93140）：捕获 Router*
using InstallRoutesFn = long (*)(void *, void *, void *, void *, void *, void *, void *, void *);
extern "C" void *g_install_orig;
long on_install_routes(void *a0, void *a1, void *a2, void *a3, void *a4, void *a5, void *a6, void *a7) {
  auto orig = (InstallRoutesFn)g_install_orig;
  if (!orig) { flog("installRoutes: no orig"); return 0; }
  long ret = orig(a0, a1, a2, a3, a4, a5, a6, a7);
  if (a1 && !g_router.load()) {
    const uintptr_t r = (uintptr_t)a1 & 0x00FFFFFFFFFFFFFFULL;
    g_router.store(r);
    flog("router captured @0x%llx", (unsigned long long)r);
  }
  (void)a0; (void)a2; (void)a3; (void)a4; (void)a5; (void)a6; (void)a7;
  return ret;
}
void *g_install_orig = nullptr;

// RouteMatcher vtable 函数（离线 vtable.py 解出，file vaddr）
static const uintptr_t kRouteMatcherFns[10] = {
    0x9f9602c, 0x9f961a8, 0x9f8e1e4, 0x9f8e528, 0x9f8e878,
    0x9f8e964, 0x9f8ebf4, 0x9f8ed18, 0x9f8eedc, 0x9f8eff4,
};

bool install_route_matcher_hooks() {
  const uintptr_t lb = g_lib_base.load();
  if (!lb) return false;
  int ok = 0;
  for (int i = 0; i < 10; ++i) {
    void *stub = nullptr;
    switch (i) {
      case 0: stub = (void *)&probe_stub_0; break;
      case 1: stub = (void *)&probe_stub_1; break;
      case 2: stub = (void *)&probe_stub_2; break;
      case 3: stub = (void *)&probe_stub_3; break;
      case 4: stub = (void *)&probe_stub_4; break;
      case 5: stub = (void *)&probe_stub_5; break;
      case 6: stub = (void *)&probe_stub_6; break;
      case 7: stub = (void *)&probe_stub_7; break;
      case 8: stub = (void *)&probe_stub_8; break;
      case 9: stub = (void *)&probe_stub_9; break;
      default: continue;
    }
    const uintptr_t target = lb + kRouteMatcherFns[i];
    const int rc = pl::memory::hook((void *)target, stub, (void **)&g_hook_orig[i],
                                    pl::memory::Normal);
    flog("RM hook slot%d target=0x%llx rc=%d", i, (unsigned long long)target, rc);
    if (rc == 0) ++ok;
  }
  flog("RM hooks installed=%d", ok);
  return ok > 0;
}

void setup_matcher_hooks() {
  if (!g_running.load()) return;
  const uintptr_t router = g_router.load();
  if (!router) return;
  const uintptr_t lb = g_lib_base.load();
  auto mapped = [&](uintptr_t p) {
    p &= 0x00FFFFFFFFFFFFFFULL;
    if (!p) return false;
    MapRange r = find_range(p);
    return r.start != 0;
  };
  auto in_lib = [&](uintptr_t p) { return p >= lb && p < lb + 0x15000000ULL; };
  // [router+0x70] = RouteMatcher*
  uintptr_t matcher_ptr_addr = router + 0x70;
  if (!mapped(matcher_ptr_addr)) { flog("matcher: router+0x70 unmapped"); return; }
  uintptr_t matcher = *(uintptr_t *)matcher_ptr_addr & 0x00FFFFFFFFFFFFFFULL;
  if (!mapped(matcher)) { flog("matcher: null matcher"); return; }
  uintptr_t vtbl = *(uintptr_t *)matcher;
  if (!in_lib(vtbl)) { flog("matcher: vtable not in lib 0x%llx", (unsigned long long)vtbl); return; }
  flog("matcher=0x%llx vtbl=0x%llx", (unsigned long long)matcher, (unsigned long long)vtbl);
  int hooked = 0;
  for (int i = 0; i < 8; ++i) {
    uintptr_t fn = *(uintptr_t *)(vtbl + 8 * i);
    if (!in_lib(fn)) continue;
    void *stub = nullptr;
    switch (i) {
      case 0: stub = (void *)&probe_stub_0; break;
      case 1: stub = (void *)&probe_stub_1; break;
      case 2: stub = (void *)&probe_stub_2; break;
      case 3: stub = (void *)&probe_stub_3; break;
      case 4: stub = (void *)&probe_stub_4; break;
      case 5: stub = (void *)&probe_stub_5; break;
      case 6: stub = (void *)&probe_stub_6; break;
      case 7: stub = (void *)&probe_stub_7; break;
    }
    if (!stub) continue;
    const int rc = pl::memory::hook((void *)fn, stub, (void **)&g_hook_orig[200 + i], pl::memory::Normal);
    flog("matcher hook slot%d @0x%llx rc=%d", i, (unsigned long long)fn, rc);
    if (rc == 0) ++hooked;
  }
  g_matcher_hooked.store(hooked > 0);
  flog("matcher hooks installed=%d", hooked);
}

// ===== Dango TextFlash：闪词（新句出现时词从四周砸到位） =====
std::atomic<bool> g_show_flash{false};
std::atomic<int> g_preview_until{0};   // ms 时间戳：样式预览
struct FlashTok { std::string s; float tx = 0, ty = 0, ox = 0, oy = 0, delay = 0, size = 40; };
static std::vector<FlashTok> g_flash_toks;
static std::atomic<int> g_flash_start_ms{0};
static std::atomic<bool> g_flash_on{false};

static void build_flash(const std::string &text, int start_ms, float sw, float sh) {
  g_flash_toks.clear();
  if (text.empty() || sw <= 0 || sh <= 0) { g_flash_on.store(false); return; }
  const float fs = sh * 0.055f;
  // 分词：CJK 单字、拉丁按词
  struct Tok { std::string s; float w; };
  std::vector<Tok> toks;
  std::string word;
  auto flush = [&]() { if (!word.empty()) { toks.push_back({word, fs * 0.55f * (float)word.size()}); word.clear(); } };
  for (size_t i = 0; i < text.size();) {
    unsigned char c = (unsigned char)text[i];
    if (c < 0x80) {
      if (isalnum(c) || c == '\'') { word += (char)c; ++i; }
      else { flush(); ++i; }
    } else {
      flush();
      int len = (c >= 0xF0) ? 4 : (c >= 0xE0) ? 3 : 2;
      toks.push_back({text.substr(i, (size_t)len), fs});
      i += (size_t)len;
    }
  }
  flush();
  if (toks.empty()) { g_flash_on.store(false); return; }
  // 排版：居中，超过 66% 宽换行
  const float maxW = sw * 0.66f;
  std::vector<float> xs(toks.size()), ys(toks.size());
  float cursor = 0, rowY = 0;
  size_t rowStart = 0;
  auto flushRow = [&](size_t rs, size_t re) {
    float rw = 0;
    for (size_t k = rs; k < re; ++k) rw += toks[k].w;
    float x = (sw - rw) * 0.5f;
    for (size_t k = rs; k < re; ++k) { xs[k] = x; x += toks[k].w; ys[k] = sh * 0.26f + rowY; }
  };
  for (size_t k = 0; k < toks.size(); ++k) {
    if (cursor + toks[k].w > maxW && k > rowStart) {
      flushRow(rowStart, k);
      rowStart = k; cursor = 0; rowY += fs * 1.22f;
    }
    cursor += toks[k].w;
  }
  flushRow(rowStart, toks.size());

  g_flash_toks.reserve(toks.size());
  for (size_t k = 0; k < toks.size(); ++k) {
    FlashTok t;
    t.s = toks[k].s;
    t.tx = xs[k];
    t.ty = ys[k];
    t.size = fs;
    const int seed = start_ms * 31 + (int)k * 977;
    const float ang = (float)((seed * 2654435761u >> 9) & 0xFF) / 255.0f * 6.28318f;
    const float dist = sw * (0.10f + 0.14f * (float)((seed >> 4) & 0x3F) / 63.0f);
    t.ox = std::cos(ang) * dist;
    t.oy = std::sin(ang) * dist;
    t.delay = (float)(40 + (int)k * 38);
    g_flash_toks.push_back(t);
  }
  g_flash_start_ms.store(start_ms);
  g_flash_on.store(true);
}

static void draw_flash(std::vector<pl::modmenu::DrawCommand> &cmds, int now_ms, float sw, float sh,
                       bool in_world, uint32_t rgb_sung, uint32_t rgb_glow) {
  if (!g_show_flash.load() || !g_flash_on.load() || !in_world) return;
  const int el = now_ms - g_flash_start_ms.load();
  if (el < 0) return;
  const float life = 1100.0f;
  if ((float)el > life) { g_flash_on.store(false); return; }
  const float fade = (float)el > life - 300.0f ? std::fmax(0.0f, (life - (float)el) / 500.0f) : 1.0f;
  for (auto &t : g_flash_toks) {
    const float tt = ((float)el - t.delay) / 380.0f;
    if (tt <= 0.0f) continue;
    const float x = std::fmin(1.0f, tt);
    const float e = 1.0f - (1.0f - x) * (1.0f - x) * (1.0f - x);
    const float px = t.tx + t.ox * (1.0f - e);
    const float py = t.ty + t.oy * (1.0f - e);
    const float scl = t.size * (1.0f + 0.55f * (1.0f - e));
    const float al = std::fmin(1.0f, tt * 1.8f) * fade;
    const uint32_t a8 = (uint32_t)(al * 255.0f + 0.5f);
    auto mk = [&](float ox2, float oy2, float sz2, uint32_t color) {
      cmds.push_back(text(t.s, px + ox2, py + oy2, sz2, color));
    };
    mk(-scl * 0.05f, -scl * 0.05f, scl * 1.16f, ((a8 / 4) << 24) | (rgb_glow & 0xFFFFFFu));
    mk(0, 0, scl, (a8 << 24) | (rgb_sung & 0xFFFFFFu));
  }
}

// ===== 本地音乐（mp3/flac + 同名 lrc） =====
std::vector<std::pair<std::string, std::string>> g_local_tracks;

// 公共目录读取被系统媒体权限挡住，改为只扫描模组自己的 music 目录
static void auto_import_music() {
  if (g_data_dir.empty()) return;
  const char *srcDirs[] = { g_data_dir.c_str() };   // 模组自己的目录（游戏可读写）
  const std::string dst = g_data_dir + "/music";
  const char *dstHint = dst.c_str();
  (void)dstHint;
  mkdir(dst.c_str(), 0775);
  int copied = 0;
  for (const char *sd : srcDirs) {
    DIR *d = opendir(sd);
    if (!d) { flog("auto-import: opendir FAIL %s (errno=%d)", sd, errno); continue; }
    int entCount = 0, audioCount = 0;
    flog("auto-import: scanning %s", sd);
    while (struct dirent *ent = readdir(d)) {
      const std::string name = ent->d_name;
      if (name == "." || name == ".." || name[0] == '.') continue;
      ++entCount;
      std::string low = name;
      for (auto &c : low) c = (char)tolower((unsigned char)c);
      auto ends = [&](const char *suf) { return low.size() > strlen(suf) && low.compare(low.size() - strlen(suf), strlen(suf), suf) == 0; };
      if (!(ends(".mp3") || ends(".flac") || ends(".m4a") || ends(".ogg") || ends(".wav") || ends(".aac") || ends(".ncm") || ends(".lrc"))) continue;
      ++audioCount;
      const std::string from = std::string(sd) + "/" + name;
      const std::string to = dst + "/" + name;
      struct stat stFrom {}, stTo {};
      if (stat(from.c_str(), &stFrom) != 0) continue;
      if (stat(to.c_str(), &stTo) == 0 && stTo.st_size == stFrom.st_size) continue;   // 已存在
      FILE *fi = fopen(from.c_str(), "rb");
      if (!fi) continue;
      FILE *fo = fopen(to.c_str(), "wb");
      if (!fo) { fclose(fi); continue; }
      char buf2[1 << 16];
      size_t n = 0;
      while ((n = fread(buf2, 1, sizeof(buf2), fi)) > 0) fwrite(buf2, 1, n, fo);
      fclose(fi); fclose(fo);
      ++copied;
    }
    closedir(d);
    flog("auto-import: %s entries=%d audio=%d", sd, entCount, audioCount);
  }
  flog("auto-import: done copied=%d", copied);
}

// 把 music 目录里的 zip 压缩包自动解压（里面的音频/歌词导入后删除 zip）
static void extract_zips_in_music_dir() {
  if (g_data_dir.empty()) return;
  resolve_shared_music_dir();
  std::vector<std::string> scanDirs;
  if (!g_shared_music.empty()) scanDirs.push_back(g_shared_music);
  const std::string instDir = g_data_dir + "/music";
  if (std::find(scanDirs.begin(), scanDirs.end(), instDir) == scanDirs.end()) scanDirs.push_back(instDir);
  struct ZipJob { std::string path; std::string dest; };
  std::vector<ZipJob> zips;
  for (const auto &dir : scanDirs) {
    DIR *d = opendir(dir.c_str());
    if (!d) continue;
    while (struct dirent *ent = readdir(d)) {
      std::string name = ent->d_name;
      if (name.size() > 4) {
        std::string low = name;
        for (auto &c : low) c = (char)tolower((unsigned char)c);
        if (low.compare(low.size() - 4, 4, ".zip") == 0) {
          const std::string dest = (dir == g_shared_music) ? g_shared_music : instDir;
          zips.push_back({dir + "/" + name, dest});
        }
      }
    }
    closedir(d);
  }
  if (zips.empty()) return;
  JNIEnv *env = nullptr;
  if (g_vm) g_vm->GetEnv((void **)&env, JNI_VERSION_1_6);
  if (!env) return;
  for (auto &job : zips) {
    const std::string &zp = job.path;
    jclass fisCls = env->FindClass("java/io/FileInputStream");
    jmethodID fisCtor = fisCls ? env->GetMethodID(fisCls, "<init>", "(Ljava/lang/String;)V") : nullptr;
    jstring js = env->NewStringUTF(zp.c_str());
    jobject fis = (fisCtor && js) ? env->NewObject(fisCls, fisCtor, js) : nullptr;
    if (!fis) { env->ExceptionClear(); continue; }
    const int got = import_zip_stream(env, fis, job.dest);
    jmethodID closeM = fisCls ? env->GetMethodID(fisCls, "close", "()V") : nullptr;
    if (closeM) env->CallVoidMethod(fis, closeM);
    if (env->ExceptionCheck()) env->ExceptionClear();
    std::remove(zp.c_str());
    flog("unzip: %s -> %d files (dest=%s)", zp.c_str(), got, job.dest.c_str());
  }
}

bool ensure_shared_music_dir(std::string &out_path) {
  const std::string dir = "/sdcard/Android/media/org.levimc.launcher/minecraft/DangoMusic";
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  DIR *dp = opendir(dir.c_str());
  if (!dp) {
    flog("fs: create shared dir failed: %s (errno=%d)", dir.c_str(), errno);
    return false;
  }
  closedir(dp);
  // 写一份说明（如果还没有）
  const std::string readme = dir + "/把歌放这里.txt";
  if (access(readme.c_str(), F_OK) != 0) {
    if (FILE *f = fopen(readme.c_str(), "w")) {
      fprintf(f, "把歌曲文件（mp3/flac/m4a/ogg/wav/aac/ncm）放进这个文件夹\n然后进游戏：点悬浮球 → 本地 → 重新扫描\n");
      fclose(f);
    }
  }
  g_shared_music = dir;
  out_path = dir;
  return true;
}

static int count_audio_in_dir(const char *d) {
  DIR *dp = opendir(d);
  if (!dp) return -1;
  int n = 0;
  while (struct dirent *de = readdir(dp)) {
    if (de->d_name[0] == '.') continue;
    std::string low = de->d_name;
    for (auto &c : low) c = (char)tolower((unsigned char)c);
    if (low.size() > 4 && (low.compare(low.size()-4,4,".mp3")==0 || low.compare(low.size()-4,4,".ncm")==0 ||
        low.compare(low.size()-4,4,".m4a")==0 || low.compare(low.size()-4,4,".ogg")==0)) ++n;
    else if (low.size() > 5 && low.compare(low.size()-5,5,".flac")==0) ++n;
  }
  closedir(dp);
  return n;
}

void resolve_shared_music_dir() {
  static bool checked = false;
  static std::string resolved;
  if (checked) { g_shared_music = resolved; return; }
  checked = true;
  const char *cands[] = {
      "/sdcard/Android/media/org.levimc.launcher/minecraft/DangoMusic",
  };
  std::string first_usable;
  std::string best;
  int best_n = 0;
  for (const char *d : cands) {
    std::error_code ec;
    std::filesystem::create_directories(d, ec);
    const int n = count_audio_in_dir(d);
    if (n < 0) continue;
    if (first_usable.empty()) first_usable = d;
    if (n > best_n) { best_n = n; best = d; }
    flog("local: shared candidate %s -> %d audio, opendir ok", d, n);
  }
  resolved = !best.empty() ? best : first_usable;
  g_shared_music = resolved;
  if (!resolved.empty()) flog("local: shared music dir = %s (%d audio)", resolved.c_str(), best_n);
  else flog("local: no shared music dir (use data/music)");
}

static void scan_local_music() {
  g_local_tracks.clear();
  resolve_shared_music_dir();
  const std::string ownDir = g_data_dir + "/music";
  // 扫描共享音乐目录（实例外，所有实例共用）+ 本实例自己的 data/music（同名去重）
  resolve_shared_music_dir();
  std::vector<std::string> dirs;
  {
    const char *sc[] = {
        "/sdcard/Android/media/org.levimc.launcher/minecraft/DangoMusic",
    };
    for (const char *c : sc) { if (count_audio_in_dir(c) >= 0) dirs.push_back(c); }
  }
  dirs.push_back(ownDir);
  for (const auto &ds : dirs) {
    const char *d = ds.c_str();
    { if (g_local_tracks.size() >= 40) break; }
    DIR *dp = opendir(d);
    if (!dp) { flog("local: opendir fail %s", d); continue; }
    struct dirent *de;
    int found = 0;
    while ((de = readdir(dp)) != nullptr) {
      if (de->d_name[0] == '.') continue;
      std::string fn = de->d_name;
      if (fn.size() < 5) continue;
      std::string low = fn;
      for (auto &c : low) c = (char)tolower((unsigned char)c);
      const bool okExt = (low.size() > 4 && (low.compare(low.size()-4,4,".mp3")==0 ||
                          low.compare(low.size()-4,4,".m4a")==0 ||
                          low.compare(low.size()-4,4,".ogg")==0)) ||
                         (low.size() > 5 && low.compare(low.size()-5,5,".flac")==0) ||
                         (low.size() > 4 && low.compare(low.size()-4,4,".ncm")==0);
      if (!okExt) continue;
      {
        bool dup = false;
        for (auto &t : g_local_tracks) if (t.first == fn) { dup = true; break; }
        if (dup) continue;
        g_local_tracks.push_back({fn, std::string(d) + "/" + fn});
      }
      ++found;
      if (g_local_tracks.size() >= 40) break;
    }
    closedir(dp);
    flog("local: %s -> %d files", d, found);
    if (g_local_tracks.size() >= 40) break;
  }
  flog("local: scanned %zu tracks", g_local_tracks.size());
  identify_unknown_tracks_bg();
}

// 读取本地音频时长（毫秒），用于歌词匹配校验
static int local_audio_duration_ms(const std::string &path) {
  JNIEnv *env = nullptr;
  if (!g_vm) return 0;
  bool attached = false;
  if (g_vm->GetEnv((void **)&env, JNI_VERSION_1_6) != JNI_OK) {
    if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return 0;
    attached = true;
  }
  int out = 0;
  jclass cls = env->FindClass("android/media/MediaMetadataRetriever");
  if (!cls) { env->ExceptionClear(); return 0; }
  jmethodID ctor = env->GetMethodID(cls, "<init>", "()V");
  jmethodID setDs = env->GetMethodID(cls, "setDataSource", "(Ljava/lang/String;)V");
  jmethodID extract = env->GetMethodID(cls, "extractMetadata", "(I)Ljava/lang/String;");
  jmethodID rel = env->GetMethodID(cls, "release", "()V");
  jobject r = (ctor && setDs) ? env->NewObject(cls, ctor) : nullptr;
  if (r) {
    jstring js = env->NewStringUTF(path.c_str());
    env->CallVoidMethod(r, setDs, js);
    if (env->ExceptionCheck()) { env->ExceptionClear(); }
    else if (extract) {
      jstring ds = (jstring)env->CallObjectMethod(r, extract, (jint)9);   // METADATA_KEY_DURATION
      if (env->ExceptionCheck()) { env->ExceptionClear(); ds = nullptr; }
      if (ds) {
        const char *c = env->GetStringUTFChars(ds, nullptr);
        if (c) { out = atoi(c); env->ReleaseStringUTFChars(ds, c); }
      }
    }
    if (rel) env->CallVoidMethod(r, rel);
    if (env->ExceptionCheck()) env->ExceptionClear();
  }
  if (attached) g_vm->DetachCurrentThread();
  return out;
}

// ===== 歌名识别缓存（列表显示去掉歌手）=====
static std::mutex g_tc_mu;
static std::map<std::string, std::string> g_tc_title;

static void title_cache_load() {
  std::lock_guard<std::mutex> lk(g_tc_mu);
  FILE *f = fopen((g_data_dir + "/title_cache.txt").c_str(), "rb");
  if (!f) return;
  char line[1024];
  while (fgets(line, sizeof(line), f)) {
    std::string s(line);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    const size_t t1 = s.find('\t');
    if (t1 == std::string::npos) continue;
    g_tc_title[s.substr(0, t1)] = s.substr(t1 + 1);
  }
  fclose(f);
}

static void title_cache_save() {
  std::map<std::string, std::string> cp;
  { std::lock_guard<std::mutex> lk(g_tc_mu); cp = g_tc_title; }
  FILE *f = fopen((g_data_dir + "/title_cache.txt").c_str(), "wb");
  if (!f) return;
  for (auto &kv : cp) fprintf(f, "%s\t%s\n", kv.first.c_str(), kv.second.c_str());
  fclose(f);
}

static void title_cache_put(const std::string &base, const std::string &title) {
  if (base.empty() || title.empty()) return;
  {
    std::lock_guard<std::mutex> lk(g_tc_mu);
    if (g_tc_title.count(base) && g_tc_title[base] == title) return;
    g_tc_title[base] = title;
  }
  title_cache_save();
}

static std::string title_cache_get(const std::string &base) {
  std::lock_guard<std::mutex> lk(g_tc_mu);
  auto it = g_tc_title.find(base);
  return it == g_tc_title.end() ? std::string() : it->second;
}

// 取 json 里最后一个 "key":"..."（歌曲对象里真正的歌名/歌手在嵌套之后）
static std::string local_last_str(const std::string &js, const char *key) {
  const std::string pat = std::string("\"") + key + "\":\"";
  std::string out;
  size_t pos = 0;
  for (;;) {
    auto p = js.find(pat, pos);
    if (p == std::string::npos) break;
    size_t i = p + pat.size();
    std::string v;
    for (; i < js.size(); ++i) {
      if (js[i] == '\\' && i + 1 < js.size()) { v.push_back(js[i]); v.push_back(js[++i]); continue; }
      if (js[i] == '"') break;
      v.push_back(js[i]);
    }
    out = v;
    pos = i + 1;
  }
  return out;
}
static long long local_last_ll(const std::string &js, const char *key) {
  const std::string pat = std::string("\"") + key + "\":";
  long long out = 0;
  size_t pos = 0;
  for (;;) {
    auto p = js.find(pat, pos);
    if (p == std::string::npos) break;
    size_t i = p + pat.size();
    bool neg = false;
    if (i < js.size() && js[i] == '-') { neg = true; ++i; }
    long long v = 0; bool any = false;
    while (i < js.size() && js[i] >= '0' && js[i] <= '9') { v = v * 10 + (js[i] - '0'); ++i; any = true; }
    if (any) out = neg ? -v : v;
    pos = i;
  }
  return out;
}

// 识别一首本地歌曲：返回网易云 id，并给出正确的歌名/歌手
static long long identify_local_song_simple(const std::string &base, int dur,
                                            std::string *titleOut, std::string *artistOut) {
  std::string fname = base;
  for (auto &c : fname) if (c == '_') c = ' ';
  std::string l, r;
  size_t sep = fname.find(" - ");
  if (sep == std::string::npos) sep = fname.find(" – ");
  if (sep == std::string::npos) sep = fname.find(" — ");
  const bool hasSep = (sep != std::string::npos);
  if (hasSep) { l = fname.substr(0, sep); r = fname.substr(sep + 3); }
  auto norm = [](std::string s) {
    // 去掉括号里的补充说明（如 (Live) / （人鱼的眼泪）），提高匹配率
    std::string core;
    int depth = 0;
    for (unsigned char c : s) {
      if (c == '(' || c == 0xEF) { ++depth; continue; }   // 0xEF 起头可能是全角括号
      if (c == ')' ) { if (depth > 0) --depth; continue; }
      if (depth == 0) core.push_back((char)c);
    }
    if (core.empty()) core = s;
    std::string o;
    for (unsigned char c : core)
      if (!(c < 0x80 && (c == ' ' || c == '(' || c == ')' || c == '-' || c == '.' || c == ',' ||
                         c == '\'' || c == '"' || c == '!' || c == '?' || c == '&' || c == '/')))
        o.push_back((char)c);
    return o;
  };
  long long bestId = 0; int bestScore = -1;
  std::string bestName, bestArtist;
  auto doQuery = [&](const std::string &raw, const std::string &qtitle, const std::string &qartist) {
    std::string js = jni_http_get("https://music.163.com/api/search/get?s=" + url_encode(raw) +
                                  "&type=1&offset=0&limit=8");
    auto sp = js.find("\"songs\"");
    if (sp == std::string::npos) return;
    auto lb = js.find('[', sp);
    if (lb == std::string::npos) return;
    int depth = 1; bool in_str = false, esc = false; size_t obj_start = 0;
    for (size_t i = lb + 1; i < js.size(); ++i) {
      const char c = js[i];
      if (in_str) {
        if (esc) esc = false;
        else if (c == '\\') esc = true;
        else if (c == '"') in_str = false;
        continue;
      }
      if (c == '"') { in_str = true; continue; }
      if (c == '{') { if (depth == 1) obj_start = i; ++depth; }
      else if (c == '[') ++depth;
      else if (c == '}') {
        if (depth == 2) {
          const std::string obj = js.substr(obj_start, i - obj_start + 1);
          const std::string nm = local_last_str(obj, "name");
          const long long id = local_last_ll(obj, "id");
          const std::string art = local_last_str(obj, "artists");
          const std::string nt = norm(qtitle), nr = norm(nm);
          if (id > 0 && !nt.empty() && !nr.empty()) {
            int score = 0;
            if (nr == nt) score += 40;
            else if (nr.find(nt) != std::string::npos || nt.find(nr) != std::string::npos) score += 25;
            if (score > 0) {
              const std::string na = norm(qartist), car = norm(art);
              if (!na.empty() && !car.empty()) {
                if (car.find(na) != std::string::npos || na.find(car) != std::string::npos) score += 30;
                else score -= 10;
              }
              if (dur > 1000) {
                int cdur = 0;
                auto dp = obj.find("\"duration\":");
                if (dp != std::string::npos) cdur = atoi(obj.c_str() + dp + 11);
                if (cdur > 0) {
                  const int diff = std::abs(cdur * 1000 - dur);
                  if (diff <= 3000) score += 40;
                  else if (diff <= 8000) score += 15;
                  else score -= 25;
                }
              }
              if (score > bestScore) { bestScore = score; bestId = id; bestName = nm; }
            }
          }
        }
        --depth;
      } else if (c == ']') { --depth; if (depth <= 0) break; }
    }
  };
  if (hasSep) {
    doQuery(l + " " + r, r, l);
    doQuery(r + " " + l, l, r);
    doQuery(r, r, l);
    doQuery(l, l, r);
  } else {
    doQuery(fname, fname, "");
  }
  if (bestId > 0 && bestScore >= 15) {
    if (titleOut) *titleOut = bestName;
    if (artistOut) *artistOut = bestArtist;
    flog("local: identified id=%lld title='%s' score=%d", bestId, bestName.c_str(), bestScore);
    return bestId;
  }
  return 0;
}

static void identify_unknown_tracks_bg() {
  // 先在当前线程做快照，后台线程不再直接读 g_local_tracks（重新扫描会清空它）
  std::vector<std::pair<std::string, std::string>> snap;
  for (auto &t : g_local_tracks) {
    std::string base = t.first;
    size_t d = base.rfind('.');
    if (d != std::string::npos) base = base.substr(0, d);
    if (!title_cache_get(base).empty()) continue;
    snap.emplace_back(base, t.second);
    if (snap.size() >= 40) break;
  }
  if (snap.empty()) return;
  std::thread([snap] {
    static std::atomic<bool> busy{false};
    if (busy.exchange(true)) return;
    struct BusyGuard { std::atomic<bool> &b; ~BusyGuard() { b.store(false); } } bg{busy};
    if (!g_online_lyrics.load()) return;
    int done = 0;
    for (auto &it : snap) {
      if (!g_online_lyrics.load()) break;
      std::string title;
      const long long id = identify_local_song_simple(it.first, local_audio_duration_ms(it.second), &title, nullptr);
      if (id > 0) { title_cache_put(it.first, title); ++done; }
      std::this_thread::sleep_for(std::chrono::milliseconds(120));
    }
    if (done > 0) flog("local: identified %d new tracks", done);
  }).detach();
}

static void play_local_track(int i) {
  if (i < 0 || i >= (int)g_local_tracks.size()) return;
  g_local_cur.store(i);
  clear_lyrics_now();
  g_lyric_reset.store(true);
  g_song_serial.fetch_add(1);
  const int my_serial = g_song_serial.load();
  g_audio_finished.store(false);
  {
    std::string k = g_local_tracks[(size_t)i].first;   // 文件名作为 key
    sync_set_song(k);
  }
  const std::string &path = g_local_tracks[(size_t)i].second;
  {
    // 先按文件名立即更新“正在播放”标题（NCM 解密/歌词加载较慢，切歌后标题不能再等线程结束）
    std::string t = path;
    size_t sl = t.rfind('/'); if (sl != std::string::npos) t = t.substr(sl + 1);
    size_t dt = t.rfind('.'); if (dt != std::string::npos) t = t.substr(0, dt);
    for (auto &c : t) if (c == '_') c = ' ';
    set_now_title(t);
  }
  std::string low = path;
  for (auto &c : low) c = (char)tolower((unsigned char)c);
  if (low.size() >= 4 && low.compare(low.size() - 4, 4, ".ncm") == 0) {
    g_stream_mode.store(false);
    play_local_ncm(path);
    return;
  }
  g_local_audio_path = path;
  g_stream_mode.store(false);
  // 同名 lrc
  std::string lrcPath = path;
  size_t dot = lrcPath.rfind('.');
  if (dot != std::string::npos) lrcPath = lrcPath.substr(0, dot) + ".lrc";
  std::FILE *f = fopen(lrcPath.c_str(), "rb");
  if (f) {
    std::string all;
    char buf[8192]; size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) all.append(buf, n);
    fclose(f);
    std::string text = all;
    // 去 BOM
    if (text.size() > 3 && (unsigned char)text[0] == 0xEF) text = text.substr(3);
    parse_lrc_text(text);
    flog("local: lrc loaded %s (%zu bytes)", lrcPath.c_str(), all.size());
  } else {
    flog("local: no lrc for %s, try netease auto-match", path.c_str());
    std::string fname = path;
    size_t slash = fname.rfind('/');
    if (slash != std::string::npos) fname = fname.substr(slash + 1);
    size_t dot2 = fname.rfind('.');
    if (dot2 != std::string::npos) fname = fname.substr(0, dot2);
    for (auto &c : fname) if (c == '_') c = ' ';
    std::thread([fname, path, my_serial] {
      // 解析「歌手 - 歌名」，并做结果校验以降低错配
      std::string artist, title;
      size_t sep = fname.find(" - ");
      if (sep == std::string::npos) sep = fname.find(" – ");
      if (sep == std::string::npos) sep = fname.find(" — ");
      if (sep != std::string::npos) {
        artist = fname.substr(0, sep);
        title = fname.substr(sep + 3);
      } else {
        std::string low = fname;
        for (auto &c : low) c = (char)tolower((unsigned char)c);
        size_t sp = low.rfind(' ');
        if (sp != std::string::npos) { artist = fname.substr(0, sp); title = fname.substr(sp + 1); }
        else title = fname;
      }
      auto norm = [](std::string s) {
        std::string o;
        for (unsigned char c : s) {
          // 只过滤 ASCII 空白/标点，中文按字节原样保留
          if (c < 0x80 && (c == ' ' || c == '(' || c == ')' || c == '-' || c == '.' || c == ',' ||
                           c == '\'' || c == '"' || c == '!' || c == '?' || c == '&' || c == '/')) continue;
          o.push_back((char)c);
        }
        return o;
      };
      // 多候选择优：标题 + 歌手 + 时长（避免同名的别的歌）
      const int localDur = local_audio_duration_ms(path);
      flog("local: dur=%dms title='%s' artist='%s'", localDur, title.c_str(), artist.c_str());
      auto stale = [&]() { return my_serial != g_song_serial.load(); };
      // ---- QQ 音乐歌词候选（与网易云同时比对，最后选分数更高的） ----
      std::string qq_best_mid, qq_best_album, qq_best_title, qq_best_artist;
      long long qq_best_songid = 0;
      int qq_best_dur_s = 0;
      int qq_best_score = -1;
      {
        auto strip_parens = [](std::string s) {
          const char *pairs[4][2] = {{"(", ")"}, {"（", "）"}, {"[", "]"}, {"【", "】"}};
          for (auto &pr : pairs) {
            const std::string op = pr[0], cl = pr[1];
            for (;;) {
              auto a = s.find(op);
              if (a == std::string::npos) break;
              auto b = s.find(cl, a + op.size());
              if (b == std::string::npos) break;
              s.erase(a, b - a + cl.size());
            }
          }
          return s;
        };
        struct Qc { std::string mid, name, artist, album; long long songid; int dur_s; };
        auto qq_search = [&](const std::string &raw) {
          std::vector<Qc> out;
          std::string js = jni_http_get("https://c.y.qq.com/soso/fcgi-bin/client_search_cp?w=" +
                                        url_encode(raw) + "&format=json&p=1&n=8");
          // QQ 返回里有两个 list：semantic.list（空）在前，song.list 在后面，必须取 song 里的
          auto sp = js.find("\"song\"");
          if (sp == std::string::npos) sp = 0;
          auto lp = js.find("\"list\"", sp);
          if (lp == std::string::npos) return out;
          auto lb = js.find('[', lp);
          if (lb == std::string::npos) return out;
          int depth = 1; bool in_str = false, esc = false; size_t obj_start = 0;
          for (size_t i = lb + 1; i < js.size(); ++i) {
            const char c = js[i];
            if (in_str) {
              if (esc) esc = false;
              else if (c == '\\') esc = true;
              else if (c == '"') in_str = false;
              continue;
            }
            if (c == '"') { in_str = true; continue; }
            if (c == '{') { if (depth == 1) obj_start = i; ++depth; }
            else if (c == '[') ++depth;
            else if (c == '}') {
              if (depth == 2) {
                const std::string obj = js.substr(obj_start, i - obj_start + 1);
                Qc cd{};
                cd.mid = json_str_field(obj, "songmid");
                cd.name = json_str_field(obj, "songname");
                cd.album = json_str_field(obj, "albumname");
                cd.songid = json_ll_field(obj, "songid");
                auto sp2 = obj.find("\"singer\"");
                if (sp2 != std::string::npos) {
                  auto lb2 = obj.find('[', sp2);
                  if (lb2 != std::string::npos) {
                    size_t p = lb2;
                    for (;;) {
                      auto np = obj.find("\"name\":\"", p);
                      if (np == std::string::npos) break;
                      np += 8;
                      std::string raw_nm;
                      for (size_t k = np; k < obj.size(); ++k) {
                        if (obj[k] == '\\' && k + 1 < obj.size()) { raw_nm += obj[k]; raw_nm += obj[++k]; continue; }
                        if (obj[k] == '"') break;
                        raw_nm += obj[k];
                      }
                      const std::string nm = json_unescape(raw_nm);
                      if (!nm.empty()) { if (!cd.artist.empty()) cd.artist += "/"; cd.artist += nm; }
                      p = np + raw_nm.size() + 1;
                    }
                  }
                }
                cd.dur_s = json_int_field(obj, "interval");
                if (!cd.mid.empty() && !cd.name.empty()) out.push_back(cd);
              }
              --depth;
            } else if (c == ']') {
              --depth;
              if (depth <= 0) break;
            }
          }
          return out;
        };
        auto qq_score = [&](const Qc &cd, const std::string &qtitle, const std::string &qartist) -> int {
          const std::string nt = norm(strip_parens(qtitle)), nr = norm(strip_parens(cd.name));
          if (nt.empty() || nr.empty()) return -1000;
          int score = 0;
          const bool title_exact = (nr == nt);
          if (title_exact) score += 40;
          else if (nr.find(nt) != std::string::npos || nt.find(nr) != std::string::npos) score += 25;
          else return -1000;
          // 本地是普通版时，别选到演唱会/现场/DJ/Remix/伴奏等版本（时间轴和歌词都不同）
          auto has_variant = [](const std::string &s) {
            static const char *kw[] = {"演唱会", "现场", "Live", "live", "LIVE", "DJ", "dj", "Remix",
                                       "remix", "REMIX", "伴奏", "纯音乐", "翻唱", "Cover", "cover",
                                       "加速", "慢速", "降调", "升调", "片段", "试听", "铃声",
                                       "演奏", "钢琴版", "吉他版"};
            for (auto k : kw) if (s.find(k) != std::string::npos) return true;
            return false;
          };
          if (has_variant(cd.name) && !has_variant(qtitle)) score -= 60;
          const std::string na = norm(qartist), car = norm(cd.artist);
          if (!na.empty() && !car.empty()) {
            if (car.find(na) != std::string::npos || na.find(car) != std::string::npos) score += 30;
            else return -1000;   // QQ 上歌手对不上直接不要
          } else if (na.empty()) {
            // 只有标题的查询：要求标题完全相同且时长接近，避免配到同名不同歌
            if (!title_exact) return -1000;
            if (!(localDur > 1000 && cd.dur_s > 0 && std::abs(cd.dur_s * 1000 - localDur) <= 3000)) return -1000;
          }
          if (cd.dur_s > 0 && localDur > 1000) {
            const int diff = std::abs(cd.dur_s * 1000 - localDur);
            if (diff <= 3000) score += 40;
            else if (diff <= 8000) score += 20;
            else if (diff <= 15000) score += 5;
            else score -= 30;
          }
          return score;
        };
        for (int qi = 0; qi < 2; ++qi) {
          if (qi == 1 && (qq_best_score >= 50 || artist.empty())) break;
          const std::string raw = (qi == 0) ? (title + " " + artist) : title;
          if (raw.empty()) continue;
          const auto cands = qq_search(raw);
          for (auto &cd : cands) {
            const int sc = qq_score(cd, title, (qi == 0) ? artist : "");
            flog("qq: cand mid=%s name='%s' artist='%s' dur=%ds score=%d",
                 cd.mid.c_str(), cd.name.c_str(), cd.artist.c_str(), cd.dur_s, sc);
            if (sc > qq_best_score) {
              qq_best_score = sc; qq_best_mid = cd.mid; qq_best_songid = cd.songid;
              qq_best_album = cd.album; qq_best_dur_s = cd.dur_s;
              qq_best_title = cd.name; qq_best_artist = cd.artist;
            }
          }
        }
        flog("local: qq best score=%d mid=%s", qq_best_score, qq_best_mid.c_str());
      }
      struct Cand { long long id; std::string name, artist; int dur; };
      // 去掉嵌套的 album / artists / alias / transNames，再取顶层字段
      auto strip_nested = [](std::string obj, const std::string &key) {
        const std::string pat = "\"" + key + "\":";
        for (int guard = 0; guard < 8; ++guard) {
          auto p = obj.find(pat);
          if (p == std::string::npos) break;
          size_t i = p + pat.size();
          if (i >= obj.size()) break;
          const char open = obj[i];
          const char close = (open == '{') ? '}' : (open == '[' ? ']' : 0);
          if (!close) break;
          int depth = 0; bool in_str = false, esc = false;
          size_t j = i;
          bool done = false;
          for (; j < obj.size(); ++j) {
            const char c = obj[j];
            if (in_str) {
              if (esc) esc = false;
              else if (c == '\\') esc = true;
              else if (c == '"') in_str = false;
              continue;
            }
            if (c == '"') { in_str = true; continue; }
            if (c == open) ++depth;
            else if (c == close) {
              --depth;
              if (depth == 0) { ++j; done = true; break; }
            }
          }
          if (!done) break;
          obj.erase(p, j - p);
        }
        return obj;
      };
      auto parse_cands = [&](const std::string &js) {
        std::vector<Cand> out;
        auto sp = js.find("\"songs\"");
        if (sp == std::string::npos) return out;
        auto lb = js.find('[', sp);
        if (lb == std::string::npos) return out;
        int depth = 1;
        bool in_str = false, esc = false;
        size_t obj_start = 0;
        for (size_t i = lb + 1; i < js.size(); ++i) {
          const char c = js[i];
          if (in_str) {
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (c == '"') in_str = false;
            continue;
          }
          if (c == '"') { in_str = true; continue; }
          if (c == '{') {
            if (depth == 1) obj_start = i;
            ++depth;
          } else if (c == '[') {
            ++depth;
          } else if (c == '}') {
            if (depth == 2) {
              const std::string obj = js.substr(obj_start, i - obj_start + 1);
              Cand cd{};
              std::string flat = strip_nested(obj, "album");
              flat = strip_nested(flat, "artists");
              flat = strip_nested(flat, "alias");
              flat = strip_nested(flat, "transNames");
              cd.id = json_ll_field(flat, "id");
              cd.name = json_str_field(flat, "name");
              {
                auto ap = obj.find("\"artists\"");
                if (ap != std::string::npos) {
                  auto an = obj.find("\"name\":\"", ap);
                  if (an != std::string::npos) {
                    an += 8;
                    for (size_t k = an; k < obj.size(); ++k) {
                      if (obj[k] == '"') break;
                      cd.artist.push_back(obj[k]);
                    }
                  }
                }
              }
              {
                auto dp = flat.find("\"duration\":");
                if (dp != std::string::npos) cd.dur = atoi(flat.c_str() + dp + 11);
              }
              if (cd.id > 0 && !cd.name.empty()) out.push_back(cd);
            }
            --depth;
          } else if (c == ']') {
            --depth;
            if (depth <= 0) break;
          }
        }
        return out;
      };
      struct NesPick { long long id; int score; };
      auto tryQuery = [&](const std::string &raw, const std::string &qtitle, const std::string &qartist) -> NesPick {
        const std::string qs = url_encode(raw);
        std::string js = jni_http_get("https://music.163.com/api/search/get?s=" + qs +
                                      "&type=1&offset=0&limit=8");
        auto cands = parse_cands(js);
        if (cands.empty()) {
          js = jni_http_get("https://interface.music.163.com/api/search/get?s=" + qs +
                            "&type=1&offset=0&limit=8");
          cands = parse_cands(js);
        }
        flog("local: query %s -> %zu cands", raw.c_str(), cands.size());
        long long bestId = 0;
        int bestScore = -1;
        for (auto &cd : cands) {
          const std::string nt = norm(qtitle), nr = norm(cd.name);
          if (nt.empty() || nr.empty()) continue;
          int score = 0;
          if (nr == nt) score += 40;
          else if (qartist.empty()) continue;   // 只有标题的查询：标题必须完全相同，避免同名不同歌
          else if (nr.find(nt) != std::string::npos || nt.find(nr) != std::string::npos) score += 25;
          else continue;
          const std::string na = norm(qartist), car = norm(cd.artist);
          if (!na.empty() && !car.empty()) {
            if (car.find(na) != std::string::npos || na.find(car) != std::string::npos) score += 30;
            else if (car.substr(0, 2) == na.substr(0, 2)) score += 8;
            else if (nr == nt) score -= 15;          // 同名但歌手不同（可能是翻唱/转载），先保留低分
            else continue;                            // 标题也不精确、歌手也不对：同名不同歌，直接跳过
          }
          if (localDur > 1000 && cd.dur > 0) {
            const int cd_ms = (cd.dur < 10000) ? (cd.dur * 1000) : cd.dur;   // 接口返回毫秒；兼容秒
            const int diff = std::abs(cd_ms - localDur);
            if (diff <= 3000) score += 40;
            else if (diff <= 8000) score += 20;
            else if (diff <= 15000) score += 5;
            else score -= 30;
          }
          flog("local: cand id=%lld name='%s' artist='%s' dur=%d score=%d",
               cd.id, cd.name.c_str(), cd.artist.c_str(), cd.dur, score);
          if (score > bestScore) { bestScore = score; bestId = cd.id; }
        }
        if (bestId > 0 && bestScore >= 25) {
          flog("local: picked id=%lld score=%d", bestId, bestScore);
          return {bestId, bestScore};
        }
        return {0, -1};
      };
      // 文件名可能是「歌手 - 歌名」也可能是「歌名 - 歌手」，两种顺序都试，取分数高的
      long long id = 0;
      int netease_score = -1;
      {
        NesPick a = tryQuery(title + " " + artist, title, artist);
        NesPick b = (sep != std::string::npos) ? tryQuery(artist + " " + title, artist, title) : NesPick{0, -1};
        NesPick c2 = tryQuery(title, title, "");
        NesPick d2 = (sep != std::string::npos) ? tryQuery(artist, artist, "") : NesPick{0, -1};
        NesPick arr[4] = {a, b, c2, d2};
        for (auto &v : arr) if (v.id > 0) { id = v.id; netease_score = v.score; break; }
      }
      if (stale()) { flog("local: stale lyric thread (after search) dropped"); return; }
      // ---- 两边候选都拿到了：比较分数，选更合适的来源 ----
      const bool qq_ok = (qq_best_score >= 50 && !qq_best_mid.empty());
      const bool ne_ok = (id > 0);
      flog("local: source compare qq=%d ne=%d", qq_best_score, ne_ok ? netease_score : -1);
      bool use_qq = qq_ok && (!ne_ok || qq_best_score >= netease_score);
      if (use_qq) {
        // 先尝试逐字 QRC（官方逐字时间轴）
        if (qq_qrc_fetch_lyric(qq_best_mid, qq_best_songid, qq_best_title, qq_best_artist,
                               qq_best_album, qq_best_dur_s, my_serial)) {
          flog("local: qq qrc source chosen mid=%s score=%d", qq_best_mid.c_str(), qq_best_score);
          return;
        }
        g_http_ref_override = "https://y.qq.com/";
        std::string js = jni_http_get("https://c.y.qq.com/lyric/fcgi-bin/fcg_query_lyric_new.fcg?songmid=" +
                                      qq_best_mid + "&format=json&nobase64=1");
        g_http_ref_override.clear();
        const std::string qlyr = json_str_field(js, "lyric");
        const std::string qtr = json_str_field(js, "trans");
        if (!qlyr.empty()) {
          // 过滤版权/制作/推广行（QQ 歌词里常夹带「听歌就在…星曜计划」、SP/OP、词曲制作人名单）
          {
            static const char *bad[] = {"作词", "作曲", "编曲", "制作人", "监制", "吉他", "贝斯", "弦乐",
                                        "和音", "录音", "混音", "母带", "推广：", "SP：", "OP：", "发行：",
                                        "出品：", "统筹：", "企划：", "营销：", "版权", "经纪", "原唱",
                                        "词：", "曲：", "『听歌就在", "星曜计划", "未经许可", "不得翻唱",
                                        "音乐制作", "录音工作室", "混音工作室", "母带后期", "《", "TME享有"};
            std::string filtered;
            size_t p0 = 0;
            while (p0 <= qlyr.size()) {
              size_t nl = qlyr.find('\n', p0);
              std::string ln = qlyr.substr(p0, (nl == std::string::npos) ? std::string::npos : nl - p0);
              p0 = (nl == std::string::npos) ? qlyr.size() + 1 : nl + 1;
              bool drop = qq_credit_line(ln);
              if (!drop) { filtered += ln; filtered += '\n'; }
            }
            if (stale()) { flog("local: stale qq lrc dropped mid=%s", qq_best_mid.c_str()); return; }
            parse_lrc_text(filtered);
          }
          flog("local: qq lyric loaded mid=%s score=%d (netease=%d)", qq_best_mid.c_str(), qq_best_score, ne_ok ? netease_score : -1);
          if (!qtr.empty() && !stale()) parse_trans_text(qtr);
          return;
        }
        flog("qq: lyric empty mid=%s -> try netease", qq_best_mid.c_str());
      }
      if (ne_ok) {
        std::string trans;
        std::string lyr = fetch_netease_lyric(id, &trans, my_serial);
        request_cover(id);
        if (!lyr.empty() && !stale()) {
          if (g_yrc_ready.load() != 1) parse_lrc_text(lyr);
          flog("local: netease lyric loaded id=%lld score=%d (qq=%d)", id, netease_score, qq_best_score);
          if (!trans.empty() && !stale()) parse_trans_text(trans);
          if (g_online_lyrics.load() && g_yrc_ready.load() == 0 && !stale()) kugou_try_krc(title, artist);
          return;
        }
      }
      if (stale()) { flog("local: stale lyric thread (before kugou) dropped"); return; }
      flog("local: no lyrics from qq/netease -> kugou fallback");
      if (g_online_lyrics.load()) { kugou_try_krc(title, artist); kugou_try_krc(artist, title); }
    }).detach();
  }
  g_audio_started.store(false);
  g_paused.store(false);
  g_pos_ms.store(0);
  g_switch_req.store(g_song_idx.load() >= 0 ? g_song_idx.load() : 0);
  g_audio_cmd.store(2);
  {
    extern std::atomic<bool> g_audio_thread_alive;
    extern void audio_thread();
    if (!g_audio_thread_alive.load()) std::thread(audio_thread).detach();
  }
  {
    std::string t = path;
    size_t sl = t.rfind('/'); if (sl != std::string::npos) t = t.substr(sl + 1);
    size_t dt2 = t.rfind('.'); if (dt2 != std::string::npos) t = t.substr(0, dt2);
    set_now_title(t);
  }
  flog("local: play %s", path.c_str());
}


// ===================== NCM（网易云加密音乐）解密 =====================
static std::string jbytes_to_string(JNIEnv *env, jbyteArray arr) {
  if (!arr) return {};
  jsize n = env->GetArrayLength(arr);
  std::string out((size_t)n, '\0');
  env->GetByteArrayRegion(arr, 0, n, (jbyte *)&out[0]);
  return out;
}

static std::string aes_ecb_decrypt_str(const std::string &data, const unsigned char *key16) {
  std::string out;
  if (!g_vm) return out;
  JNIEnv *env = nullptr;
  bool attached = false;
  if (g_vm->GetEnv((void **)&env, JNI_VERSION_1_6) == JNI_EDETACHED) {
    if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return out;
    attached = true;
  }
  auto done = [&]() { if (attached) g_vm->DetachCurrentThread(); };
  jclass cipherCls = env->FindClass("javax/crypto/Cipher");
  jmethodID getInst = cipherCls ? env->GetStaticMethodID(cipherCls, "getInstance", "(Ljava/lang/String;)Ljavax/crypto/Cipher;") : nullptr;
  jobject cipher = getInst ? env->CallStaticObjectMethod(cipherCls, getInst, env->NewStringUTF("AES/ECB/PKCS5Padding")) : nullptr;
  if (!cipher) { jni_log_exception(env, "Cipher.getInstance"); done(); return out; }
  jclass sksCls = env->FindClass("javax/crypto/spec/SecretKeySpec");
  jmethodID sksCtor = sksCls ? env->GetMethodID(sksCls, "<init>", "([BLjava/lang/String;)V") : nullptr;
  jbyteArray keyArr = env->NewByteArray(16);
  env->SetByteArrayRegion(keyArr, 0, 16, (const jbyte *)key16);
  jobject sks = sksCtor ? env->NewObject(sksCls, sksCtor, keyArr, env->NewStringUTF("AES")) : nullptr;
  jmethodID initM = env->GetMethodID(cipherCls, "init", "(ILjava/security/Key;)V");
  // DECRYPT_MODE = 2
  if (sks) env->CallVoidMethod(cipher, initM, 2, sks);
  jbyteArray dataArr = env->NewByteArray((jsize)data.size());
  env->SetByteArrayRegion(dataArr, 0, (jsize)data.size(), (const jbyte *)data.data());
  jmethodID doFinal = env->GetMethodID(cipherCls, "doFinal", "([B)[B");
  jbyteArray res = doFinal ? (jbyteArray)env->CallObjectMethod(cipher, doFinal, dataArr) : nullptr;
  if (env->ExceptionCheck()) jni_log_exception(env, "aes decrypt");
  if (res) out = jbytes_to_string(env, res);
  done();
  return out;
}

// ===== 酷狗 KRC 逐字歌词（免登录兜底）=====
static int krc_parse_to(const std::string &text, std::vector<int32_t> &cs,
                        std::vector<int32_t> &cd, std::vector<YrcLineInfo> &li,
                        std::vector<std::pair<int, std::string>> *lines_out = nullptr) {
  cs.clear(); cd.clear(); li.clear();
  if (lines_out) lines_out->clear();
  std::string lineText;
  size_t pos = 0;
  while (pos < text.size() && (int)li.size() < kMaxYrcLines) {
    size_t nl = text.find('\n', pos);
    std::string s = (nl == std::string::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
    pos = (nl == std::string::npos) ? text.size() : nl + 1;
    while (!s.empty() && (s.back() == '\r' || s.back() == ' ')) s.pop_back();
    if (s.size() < 8 || s[0] != '[') continue;
    const size_t rb = s.find(']');
    if (rb == std::string::npos) continue;
    int lstart = 0, ldur = 0;
    if (sscanf(s.c_str() + 1, "%d,%d", &lstart, &ldur) != 2) continue;
    const int off = (int)cs.size();
    lineText.clear();
    size_t i = rb + 1;
    while (i < s.size() && (int)cs.size() < kMaxYrcChars) {
      if (s[i] != '<') { ++i; continue; }
      const size_t re = s.find('>', i);
      if (re == std::string::npos) break;
      int wo = 0, wd = 0;
      if (sscanf(s.c_str() + i + 1, "%d,%d", &wo, &wd) >= 2) {
        size_t j = re + 1;
        int nch = 0;
        for (; j < s.size() && s[j] != '<'; ++j) {
          if (((unsigned char)s[j] & 0xC0) != 0x80) ++nch;
          lineText.push_back(s[j]);
        }
        if (nch > 0) {
          const float per = std::fmax(1.0f, (float)wd / (float)nch);
          for (int k = 0; k < nch && (int)cs.size() < kMaxYrcChars; ++k) {
            cs.push_back(lstart + wo + (int)(per * (float)k));
            cd.push_back((int)per);
          }
        }
        i = j;
      } else i = re + 1;
    }
    if ((int)cs.size() > off) {
      if (lines_out) lines_out->emplace_back(lstart, lineText);
      YrcLineInfo inf;
      inf.lineStart = lstart;
      inf.off = off;
      inf.cnt = (int)cs.size() - off;
      li.push_back(inf);
    }
  }
  return (int)cs.size();
}

static void krc_publish(const std::vector<int32_t> &cs, const std::vector<int32_t> &cd,
                        const std::vector<YrcLineInfo> &li) {
  g_yrc_ready.store(0);
  int n = (int)cs.size(); if (n > kMaxYrcChars) n = kMaxYrcChars;
  for (int i = 0; i < n; ++i) { g_yrc_cs[i] = cs[(size_t)i]; g_yrc_cd[i] = cd[(size_t)i]; }
  int ln = (int)li.size(); if (ln > kMaxYrcLines) ln = kMaxYrcLines;
  for (int i = 0; i < ln; ++i) g_yrc_li[i] = li[(size_t)i];
  g_yrc_charCnt = n;
  g_yrc_lineCnt = ln;
  g_yrc_ready.store(ln > 0 ? 1 : 0);
}


// ===================== QQ 音乐逐字歌词（QRC） =====================
static std::string b64_encode(const std::string &in) {
  static const char *T = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  int v = 0, bits = -6;
  for (unsigned char c : in) {
    v = (v << 8) + c; bits += 8;
    while (bits >= 0) { out += T[(v >> bits) & 63]; bits -= 6; }
  }
  if (bits > -6) out += T[((v << 8) >> (bits + 8)) & 63];
  while (out.size() % 4) out += '=';
  return out;
}

static std::string http_post_json(const std::string &url, const std::string &body) {
  std::string out;
  if (!g_vm) return out;
  JNIEnv *env = nullptr; bool attached = false;
  if (g_vm->GetEnv((void **)&env, JNI_VERSION_1_6) == JNI_EDETACHED) {
    if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return out;
    attached = true;
  }
  auto done = [&]() { if (attached) g_vm->DetachCurrentThread(); };
  jclass urlCls = env->FindClass("java/net/URL");
  jmethodID ctor = urlCls ? env->GetMethodID(urlCls, "<init>", "(Ljava/lang/String;)V") : nullptr;
  jobject u = ctor ? env->NewObject(urlCls, ctor, env->NewStringUTF(url.c_str())) : nullptr;
  if (!u || env->ExceptionCheck()) { env->ExceptionClear(); done(); return out; }
  jmethodID openM = env->GetMethodID(urlCls, "openConnection", "()Ljava/net/URLConnection;");
  jobject conn = env->CallObjectMethod(u, openM);
  if (!conn || env->ExceptionCheck()) { env->ExceptionClear(); done(); return out; }
  jclass hcCls = env->FindClass("java/net/HttpURLConnection");
  jmethodID setM = hcCls ? env->GetMethodID(hcCls, "setRequestMethod", "(Ljava/lang/String;)V") : nullptr;
  jmethodID setDo = hcCls ? env->GetMethodID(hcCls, "setDoOutput", "(Z)V") : nullptr;
  if (setM) env->CallVoidMethod(conn, setM, env->NewStringUTF("POST"));
  if (setDo) env->CallVoidMethod(conn, setDo, JNI_TRUE);
  jclass connCls = env->FindClass("java/net/URLConnection");
  jmethodID setH = connCls ? env->GetMethodID(connCls, "setRequestProperty", "(Ljava/lang/String;Ljava/lang/String;)V") : nullptr;
  if (setH) {
    env->CallVoidMethod(conn, setH, env->NewStringUTF("Content-Type"), env->NewStringUTF("application/json"));
    env->CallVoidMethod(conn, setH, env->NewStringUTF("User-Agent"), env->NewStringUTF("okhttp/3.14.9"));
    env->CallVoidMethod(conn, setH, env->NewStringUTF("Referer"), env->NewStringUTF("https://y.qq.com/"));
    env->CallVoidMethod(conn, setH, env->NewStringUTF("Cookie"), env->NewStringUTF("tmeLoginType=-1;"));
    env->CallVoidMethod(conn, setH, env->NewStringUTF("Accept-Encoding"), env->NewStringUTF("identity"));
  }
  jmethodID getOS = hcCls ? env->GetMethodID(hcCls, "getOutputStream", "()Ljava/io/OutputStream;") : nullptr;
  jobject os = getOS ? env->CallObjectMethod(conn, getOS) : nullptr;
  if (os) {
    jclass osCls = env->FindClass("java/io/OutputStream");
    jmethodID writeM = osCls ? env->GetMethodID(osCls, "write", "([B)V") : nullptr;
    if (writeM) {
      jbyteArray arr = env->NewByteArray((jsize)body.size());
      env->SetByteArrayRegion(arr, 0, (jsize)body.size(), (const jbyte *)body.data());
      env->CallVoidMethod(os, writeM, arr);
    }
    jmethodID closeM = osCls ? env->GetMethodID(osCls, "close", "()V") : nullptr;
    if (closeM) env->CallVoidMethod(os, closeM);
  }
  if (env->ExceptionCheck()) { env->ExceptionClear(); done(); return out; }
  jmethodID getIS = connCls ? env->GetMethodID(connCls, "getInputStream", "()Ljava/io/InputStream;") : nullptr;
  jobject is = getIS ? env->CallObjectMethod(conn, getIS) : nullptr;
  if (is) {
    jclass isCls = env->FindClass("java/io/InputStream");
    jmethodID readM = isCls ? env->GetMethodID(isCls, "read", "([B)I") : nullptr;
    jbyteArray jbuf = env->NewByteArray(16384);
    for (;;) {
      jint n = readM ? env->CallIntMethod(is, readM, jbuf) : -1;
      if (n <= 0 || env->ExceptionCheck()) { if (env->ExceptionCheck()) env->ExceptionClear(); break; }
      std::string tmp((size_t)n, '\0');
      env->GetByteArrayRegion(jbuf, 0, n, (jbyte *)&tmp[0]);
      out += tmp;
      if (out.size() > 4 * 1024 * 1024) break;
    }
  }
  if (env->ExceptionCheck()) env->ExceptionClear();
  done();
  return out;
}


namespace qqdes {
static const int ENCRYPT = 1;
static const int DECRYPT = 0;
static const int SBOX[8][64] = {
  {14,4,13,1,2,15,11,8,3,10,6,12,5,9,0,7,0,15,7,4,14,2,13,1,10,6,12,11,9,5,3,8,4,1,14,8,13,6,2,11,15,12,9,7,3,10,5,0,15,12,8,2,4,9,1,7,5,11,3,14,10,0,6,13},
  {15,1,8,14,6,11,3,4,9,7,2,13,12,0,5,10,3,13,4,7,15,2,8,15,12,0,1,10,6,9,11,5,0,14,7,11,10,4,13,1,5,8,12,6,9,3,2,15,13,8,10,1,3,15,4,2,11,6,7,12,0,5,14,9},
  {10,0,9,14,6,3,15,5,1,13,12,7,11,4,2,8,13,7,0,9,3,4,6,10,2,8,5,14,12,11,15,1,13,6,4,9,8,15,3,0,11,1,2,12,5,10,14,7,1,10,13,0,6,9,8,7,4,15,14,3,11,5,2,12},
  {7,13,14,3,0,6,9,10,1,2,8,5,11,12,4,15,13,8,11,5,6,15,0,3,4,7,2,12,1,10,14,9,10,6,9,0,12,11,7,13,15,1,3,14,5,2,8,4,3,15,0,6,10,10,13,8,9,4,5,11,12,7,2,14},
  {2,12,4,1,7,10,11,6,8,5,3,15,13,0,14,9,14,11,2,12,4,7,13,1,5,0,15,10,3,9,8,6,4,2,1,11,10,13,7,8,15,9,12,5,6,3,0,14,11,8,12,7,1,14,2,13,6,15,0,9,10,4,5,3},
  {12,1,10,15,9,2,6,8,0,13,3,4,14,7,5,11,10,15,4,2,7,12,9,5,6,1,13,14,0,11,3,8,9,14,15,5,2,8,12,3,7,0,4,10,1,13,11,6,4,3,2,12,9,5,15,10,11,14,1,7,6,0,8,13},
  {4,11,2,14,15,0,8,13,3,12,9,7,5,10,6,1,13,0,11,7,4,9,1,10,14,3,5,12,2,15,8,6,1,4,11,13,12,3,7,14,10,15,6,8,0,5,9,2,6,11,13,8,1,4,10,7,9,5,0,15,14,2,3,12},
  {13,2,8,4,6,15,11,1,10,9,3,14,5,0,12,7,1,15,13,8,10,3,7,4,12,5,6,11,0,14,9,2,7,11,4,1,9,12,14,2,0,6,10,13,15,3,5,8,2,1,14,7,4,10,8,13,15,12,9,0,3,5,6,11},
};
static const int KEY_RND_SHIFT[16] = {
  1,1,2,2,2,2,2,2,1,2,2,2,2,2,2,1
};
static const int KEY_PERM_C[28] = {
  56,48,40,32,24,16,8,0,57,49,41,33,25,17,9,1,
  58,50,42,34,26,18,10,2,59,51,43,35
};
static const int KEY_PERM_D[28] = {
  62,54,46,38,30,22,14,6,61,53,45,37,29,21,13,5,
  60,52,44,36,28,20,12,4,27,19,11,3
};
static const int KEY_COMPRESSION[48] = {
  13,16,10,23,0,4,2,27,14,5,20,9,22,18,11,3,
  25,7,15,6,26,19,12,1,40,51,30,36,46,54,29,39,
  50,44,32,47,43,48,38,55,33,52,45,41,49,35,28,31
};

static inline uint32_t bitnum(const unsigned char *a, int b, int c) {
  return (uint32_t)(((a[(b / 32) * 4 + 3 - (b % 32) / 8] >> (7 - b % 8)) & 1) << c);
}
static inline uint32_t bitnum_intr(uint32_t a, int b, int c) { return ((a >> (31 - b)) & 1u) << c; }
static inline uint32_t bitnum_intl(uint32_t a, int b, int c) { return (((a << b) & 0x80000000u) >> c); }
static inline int sbox_bit(int a) { return (a & 32) | ((a & 31) >> 1) | ((a & 1) << 4); }

static void initial_permutation(const unsigned char *d, uint32_t &s0, uint32_t &s1) {
  static const int A[32] = {57,49,41,33,25,17,9,1,59,51,43,35,27,19,11,3,
                            61,53,45,37,29,21,13,5,63,55,47,39,31,23,15,7};
  static const int B[32] = {56,48,40,32,24,16,8,0,58,50,42,34,26,18,10,2,
                            60,52,44,36,28,20,12,4,62,54,46,38,30,22,14,6};
  s0 = 0; s1 = 0;
  for (int i = 0; i < 32; ++i) {
    s0 |= bitnum(d, A[i], 31 - i);
    s1 |= bitnum(d, B[i], 31 - i);
  }
}

static void inverse_permutation(uint32_t s0, uint32_t s1, unsigned char *data) {
  static const int R[8][8] = {
    {7,6,5,4,3,2,1,0},  // 这里的排列按 LDDC 原实现手工展开，见下方逐字节计算
  };
  (void)R;
  data[3] = (unsigned char)(bitnum_intr(s1, 7, 7) | bitnum_intr(s0, 7, 6) | bitnum_intr(s1, 15, 5) |
               bitnum_intr(s0, 15, 4) | bitnum_intr(s1, 23, 3) | bitnum_intr(s0, 23, 2) |
               bitnum_intr(s1, 31, 1) | bitnum_intr(s0, 31, 0));
  data[2] = (unsigned char)(bitnum_intr(s1, 6, 7) | bitnum_intr(s0, 6, 6) | bitnum_intr(s1, 14, 5) |
               bitnum_intr(s0, 14, 4) | bitnum_intr(s1, 22, 3) | bitnum_intr(s0, 22, 2) |
               bitnum_intr(s1, 30, 1) | bitnum_intr(s0, 30, 0));
  data[1] = (unsigned char)(bitnum_intr(s1, 5, 7) | bitnum_intr(s0, 5, 6) | bitnum_intr(s1, 13, 5) |
               bitnum_intr(s0, 13, 4) | bitnum_intr(s1, 21, 3) | bitnum_intr(s0, 21, 2) |
               bitnum_intr(s1, 29, 1) | bitnum_intr(s0, 29, 0));
  data[0] = (unsigned char)(bitnum_intr(s1, 4, 7) | bitnum_intr(s0, 4, 6) | bitnum_intr(s1, 12, 5) |
               bitnum_intr(s0, 12, 4) | bitnum_intr(s1, 20, 3) | bitnum_intr(s0, 20, 2) |
               bitnum_intr(s1, 28, 1) | bitnum_intr(s0, 28, 0));
  data[7] = (unsigned char)(bitnum_intr(s1, 3, 7) | bitnum_intr(s0, 3, 6) | bitnum_intr(s1, 11, 5) |
               bitnum_intr(s0, 11, 4) | bitnum_intr(s1, 19, 3) | bitnum_intr(s0, 19, 2) |
               bitnum_intr(s1, 27, 1) | bitnum_intr(s0, 27, 0));
  data[6] = (unsigned char)(bitnum_intr(s1, 2, 7) | bitnum_intr(s0, 2, 6) | bitnum_intr(s1, 10, 5) |
               bitnum_intr(s0, 10, 4) | bitnum_intr(s1, 18, 3) | bitnum_intr(s0, 18, 2) |
               bitnum_intr(s1, 26, 1) | bitnum_intr(s0, 26, 0));
  data[5] = (unsigned char)(bitnum_intr(s1, 1, 7) | bitnum_intr(s0, 1, 6) | bitnum_intr(s1, 9, 5) |
               bitnum_intr(s0, 9, 4) | bitnum_intr(s1, 17, 3) | bitnum_intr(s0, 17, 2) |
               bitnum_intr(s1, 25, 1) | bitnum_intr(s0, 25, 0));
  data[4] = (unsigned char)(bitnum_intr(s1, 0, 7) | bitnum_intr(s0, 0, 6) | bitnum_intr(s1, 8, 5) |
               bitnum_intr(s0, 8, 4) | bitnum_intr(s1, 16, 3) | bitnum_intr(s0, 16, 2) |
               bitnum_intr(s1, 24, 1) | bitnum_intr(s0, 24, 0));
}

static uint32_t f(uint32_t state, const int *key) {
  uint32_t t1 = bitnum_intl(state, 31, 0) | ((state & 0xf0000000u) >> 1) | bitnum_intl(state, 4, 5) |
                bitnum_intl(state, 3, 6) | ((state & 0x0f000000u) >> 3) | bitnum_intl(state, 8, 11) |
                bitnum_intl(state, 7, 12) | ((state & 0x00f00000u) >> 5) | bitnum_intl(state, 12, 17) |
                bitnum_intl(state, 11, 18) | ((state & 0x000f0000u) >> 7) | bitnum_intl(state, 16, 23);
  uint32_t t2 = bitnum_intl(state, 15, 0) | ((state & 0x0000f000u) << 15) | bitnum_intl(state, 20, 5) |
                bitnum_intl(state, 19, 6) | ((state & 0x00000f00u) << 13) | bitnum_intl(state, 24, 11) |
                bitnum_intl(state, 23, 12) | ((state & 0x000000f0u) << 11) | bitnum_intl(state, 28, 17) |
                bitnum_intl(state, 27, 18) | ((state & 0x0000000fu) << 9) | bitnum_intl(state, 0, 23);
  int ls[6];
  ls[0] = (int)((t1 >> 24) & 0xff); ls[1] = (int)((t1 >> 16) & 0xff); ls[2] = (int)((t1 >> 8) & 0xff);
  ls[3] = (int)((t2 >> 24) & 0xff); ls[4] = (int)((t2 >> 16) & 0xff); ls[5] = (int)((t2 >> 8) & 0xff);
  for (int i = 0; i < 6; ++i) ls[i] ^= key[i];
  uint32_t s = ((uint32_t)SBOX[0][sbox_bit(ls[0] >> 2)] << 28) |
               ((uint32_t)SBOX[1][sbox_bit(((ls[0] & 0x03) << 4) | (ls[1] >> 4))] << 24) |
               ((uint32_t)SBOX[2][sbox_bit(((ls[1] & 0x0f) << 2) | (ls[2] >> 6))] << 20) |
               ((uint32_t)SBOX[3][sbox_bit(ls[2] & 0x3f)] << 16) |
               ((uint32_t)SBOX[4][sbox_bit(ls[3] >> 2)] << 12) |
               ((uint32_t)SBOX[5][sbox_bit(((ls[3] & 0x03) << 4) | (ls[4] >> 4))] << 8) |
               ((uint32_t)SBOX[6][sbox_bit(((ls[4] & 0x0f) << 2) | (ls[5] >> 6))] << 4) |
               (uint32_t)SBOX[7][sbox_bit(ls[5] & 0x3f)];
  return bitnum_intl(s, 15, 0) | bitnum_intl(s, 6, 1) | bitnum_intl(s, 19, 2) |
         bitnum_intl(s, 20, 3) | bitnum_intl(s, 28, 4) | bitnum_intl(s, 11, 5) |
         bitnum_intl(s, 27, 6) | bitnum_intl(s, 16, 7) | bitnum_intl(s, 0, 8) |
         bitnum_intl(s, 14, 9) | bitnum_intl(s, 22, 10) | bitnum_intl(s, 25, 11) |
         bitnum_intl(s, 4, 12) | bitnum_intl(s, 17, 13) | bitnum_intl(s, 30, 14) |
         bitnum_intl(s, 9, 15) | bitnum_intl(s, 1, 16) | bitnum_intl(s, 7, 17) |
         bitnum_intl(s, 23, 18) | bitnum_intl(s, 13, 19) | bitnum_intl(s, 31, 20) |
         bitnum_intl(s, 26, 21) | bitnum_intl(s, 2, 22) | bitnum_intl(s, 8, 23) |
         bitnum_intl(s, 18, 24) | bitnum_intl(s, 12, 25) | bitnum_intl(s, 29, 26) |
         bitnum_intl(s, 5, 27) | bitnum_intl(s, 21, 28) | bitnum_intl(s, 10, 29) |
         bitnum_intl(s, 3, 30) | bitnum_intl(s, 24, 31);
}

static void crypt(const unsigned char *in, unsigned char *out, const int key[16][6]) {
  uint32_t s0 = 0, s1 = 0;
  initial_permutation(in, s0, s1);
  for (int idx = 0; idx < 15; ++idx) {
    uint32_t prev = s1;
    s1 = f(s1, key[idx]) ^ s0;
    s0 = prev;
  }
  s0 = f(s1, key[15]) ^ s0;
  inverse_permutation(s0, s1, out);
}

static void key_schedule(const unsigned char *key8, int mode, int sched[16][6]) {
  uint32_t c = 0, d = 0;
  for (int i = 0; i < 28; ++i) {
    c |= bitnum(key8, KEY_PERM_C[i], 31 - i);
    d |= bitnum(key8, KEY_PERM_D[i], 31 - i);
  }
  for (int i = 0; i < 16; ++i) {
    const int sh = KEY_RND_SHIFT[i];
    c = ((c << sh) | (c >> (28 - sh))) & 0xfffffff0u;
    d = ((d << sh) | (d >> (28 - sh))) & 0xfffffff0u;
    const int togen = (mode == DECRYPT) ? (15 - i) : i;
    for (int j = 0; j < 6; ++j) sched[togen][j] = 0;
    for (int j = 0; j < 24; ++j) sched[togen][j / 8] |= (int)bitnum_intr(c, KEY_COMPRESSION[j], 7 - (j % 8));
    for (int j = 24; j < 48; ++j) sched[togen][j / 8] |= (int)bitnum_intr(d, KEY_COMPRESSION[j] - 27, 7 - (j % 8));
  }
}

static void tripledes_key_setup(const unsigned char *key24, bool decrypt, int out[3][16][6]) {
  if (!decrypt) {
    key_schedule(key24, ENCRYPT, out[0]);
    key_schedule(key24 + 8, DECRYPT, out[1]);
    key_schedule(key24 + 16, ENCRYPT, out[2]);
  } else {
    key_schedule(key24 + 16, DECRYPT, out[0]);
    key_schedule(key24 + 8, ENCRYPT, out[1]);
    key_schedule(key24, DECRYPT, out[2]);
  }
}

static void tripledes_crypt(const unsigned char *in, unsigned char *out, const int sched[3][16][6]) {
  unsigned char a[8], b[8];
  memcpy(a, in, 8);
  for (int i = 0; i < 3; ++i) {
    crypt(a, b, sched[i]);
    memcpy(a, b, 8);
  }
  memcpy(out, a, 8);
}
}  // namespace qqdes

static std::string qrc_decrypt_hex(const std::string &hex) {
  const unsigned char QRC_KEY[24] = {
      '!', '@', '#', ')', '(', '*', '$', '%', '1', '2', '3', 'Z',
      'X', 'C', '!', '@', '!', '@', '#', ')', '(', 'N', 'H', 'L'};
  if (hex.size() < 16) return {};
  std::string raw;
  raw.resize(hex.size() / 2);
  auto hv = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  for (size_t i = 0; i + 1 < hex.size(); i += 2) {
    const int a = hv(hex[i]), b = hv(hex[i + 1]);
    if (a < 0 || b < 0) return {};
    raw[i / 2] = (char)((a << 4) | b);
  }
  int sched[3][16][6];
  qqdes::tripledes_key_setup(QRC_KEY, true, sched);
  std::string dec;
  dec.resize(raw.size());
  for (size_t i = 0; i + 7 < raw.size(); i += 8) {
    qqdes::tripledes_crypt((const unsigned char *)raw.data() + i, (unsigned char *)&dec[i], sched);
  }
  std::string out;
  z_stream zs{};
  if (inflateInit(&zs) != Z_OK) return {};
  zs.next_in = (Bytef *)dec.data();
  zs.avail_in = (uInt)dec.size();
  char buf[65536];
  int rc = Z_OK;
  while (rc == Z_OK) {
    zs.next_out = (Bytef *)buf;
    zs.avail_out = sizeof(buf);
    rc = inflate(&zs, Z_NO_FLUSH);
    const size_t got = sizeof(buf) - zs.avail_out;
    if (got) out.append(buf, got);
    if (out.size() > 2 * 1024 * 1024) break;
  }
  inflateEnd(&zs);
  flog("qrc: des dec %zu bytes -> inflate %zu bytes (rc=%d)", dec.size(), out.size(), rc);
  if (out.empty()) return {};
  return out;
}

static std::string qq_comm_with_session() {
  static std::mutex mu;
  static std::string cached_comm;
  std::lock_guard<std::mutex> lk(mu);
  if (!cached_comm.empty()) return cached_comm;
  const std::string base = "\"ct\":11,\"cv\":\"1003006\",\"v\":\"1003006\",\"os_ver\":\"15\","
      "\"phonetype\":\"24122RKC7C\",\"rom\":\"Redmi/miro/miro:15/AE3A.240806.005/OS2.0.105.0.VOMCNXM:user/release-keys\","
      "\"tmeAppID\":\"qqmusiclight\",\"nettype\":\"NETWORK_WIFI\",\"udid\":\"0\"";
  const std::string body = "{\"comm\":{" + base + "},\"request\":{\"method\":\"GetSession\",\"module\":\"music.getSession.session\",\"param\":{\"caller\":0,\"uid\":\"0\",\"vkey\":0}}}";
  const std::string js = http_post_json("https://u.y.qq.com/cgi-bin/musicu.fcg", body);
  const long long uid = json_ll_field(js, "uid");
  const std::string sid = json_str_field(js, "sid");
  const std::string ip = json_str_field(js, "userip");
  if (sid.empty()) { flog("qrc: session failed (%s)", js.substr(0, 120).c_str()); return {}; }
  cached_comm = base + ",\"uid\":\"" + std::to_string(uid) + "\",\"sid\":\"" + sid + "\",\"userip\":\"" + ip + "\"";
  flog("qrc: session ok uid=%lld sid=%s", uid, sid.substr(0, 6).c_str());
  return cached_comm;
}

static std::string xml_unescape(const std::string &s) {
  std::string o;
  for (size_t i = 0; i < s.size();) {
    if (s[i] == '&') {
      auto sc = s.find(';', i);
      if (sc != std::string::npos && sc - i <= 10) {
        const std::string e = s.substr(i + 1, sc - i - 1);
        if (e == "amp") { o += '&'; i = sc + 1; continue; }
        if (e == "lt") { o += '<'; i = sc + 1; continue; }
        if (e == "gt") { o += '>'; i = sc + 1; continue; }
        if (e == "quot") { o += '"'; i = sc + 1; continue; }
        if (e == "apos") { o += '\''; i = sc + 1; continue; }
        if (!e.empty() && e[0] == '#') {
          unsigned cp = 0;
          if (e.size() > 2 && (e[1] == 'x' || e[1] == 'X')) cp = (unsigned)strtoul(e.c_str() + 2, nullptr, 16);
          else cp = (unsigned)strtoul(e.c_str() + 1, nullptr, 10);
          if (cp > 0 && cp < 0x80) { o += (char)cp; i = sc + 1; continue; }
          if (cp >= 0x80 && cp <= 0x10FFFF) {
            if (cp < 0x800) { o += (char)(0xC0 | (cp >> 6)); o += (char)(0x80 | (cp & 0x3F)); }
            else if (cp < 0x10000) { o += (char)(0xE0 | (cp >> 12)); o += (char)(0x80 | ((cp >> 6) & 0x3F)); o += (char)(0x80 | (cp & 0x3F)); }
            else { o += (char)(0xF0 | (cp >> 18)); o += (char)(0x80 | ((cp >> 12) & 0x3F)); o += (char)(0x80 | ((cp >> 6) & 0x3F)); o += (char)(0x80 | (cp & 0x3F)); }
            i = sc + 1; continue;
          }
        }
      }
    }
    o += s[i++];
  }
  return o;
}

static bool qq_credit_line(const std::string &ln) {
  // 只过滤纯推广/版权声明类垃圾行；词/曲/编曲/制作人/SP/OP 等制作信息保留显示
  static const char *bad[] = {"『听歌就在", "星曜计划", "TME享有", "本翻译作品", "未经许可", "不得翻唱",
                              "酷狗音乐", "QQ音乐独家", "高品音质"};
  for (auto b : bad) if (ln.find(b) != std::string::npos) return true;
  return false;
}

static bool qrc_parse_content(const std::string &content, std::string &lrcOut,
                              std::vector<int32_t> &cs, std::vector<int32_t> &cd,
                              std::vector<YrcLineInfo> &li) {
  lrcOut.clear(); cs.clear(); cd.clear(); li.clear();
  size_t p = 0;
  while (p <= content.size()) {
    size_t nl = content.find('\n', p);
    std::string ln = content.substr(p, (nl == std::string::npos) ? std::string::npos : nl - p);
    p = (nl == std::string::npos) ? content.size() + 1 : nl + 1;
    while (!ln.empty() && (ln.back() == '\r' || ln.back() == ' ')) ln.pop_back();
    if (ln.size() < 4 || ln[0] != '[') continue;
    auto rb = ln.find(']');
    if (rb == std::string::npos || rb + 1 >= ln.size()) continue;
    int st = 0, du = 0;
    if (sscanf(ln.substr(1, rb - 1).c_str(), "%d,%d", &st, &du) != 2) continue;   // 跳过 [ti:...] 等标签
    const std::string rest = ln.substr(rb + 1);
    struct Qw { std::string t; int s; int d; };
    std::vector<Qw> words;
    std::string text;
    size_t i = 0;
    while (i < rest.size()) {
      size_t q = i, found_q = std::string::npos, found_e = 0;
      int ws = 0, wd = 0;
      while ((q = rest.find('(', q)) != std::string::npos) {
        size_t j = q + 1; bool d1 = false;
        while (j < rest.size() && rest[j] >= '0' && rest[j] <= '9') { j++; d1 = true; }
        if (d1 && j < rest.size() && rest[j] == ',') {
          size_t k = j + 1; bool d2 = false;
          while (k < rest.size() && rest[k] >= '0' && rest[k] <= '9') { k++; d2 = true; }
          if (d2 && k < rest.size() && rest[k] == ')') {
            ws = atoi(rest.c_str() + q + 1);
            wd = atoi(rest.c_str() + j + 1);
            found_q = q; found_e = k + 1; break;
          }
        }
        q++;
      }
      if (found_q == std::string::npos) {
        if (i < rest.size()) { std::string tail = rest.substr(i); if (!tail.empty()) { words.push_back({tail, st, 0}); text += tail; } }
        break;
      }
      std::string wc = rest.substr(i, found_q - i);
      if (!wc.empty()) { words.push_back({wc, ws, wd}); text += wc; }
      i = found_e;
    }
    if (text.empty()) continue;
    if (qq_credit_line(text)) continue;
    char tb[40];
    snprintf(tb, sizeof(tb), "[%02d:%02d.%03d]", st / 60000, (st / 1000) % 60, st % 1000);
    lrcOut += tb; lrcOut += text; lrcOut += '\n';
    const int off = (int)cs.size();
    for (auto &w : words) {
      int nch = 0;
      for (unsigned char ch : w.t) if ((ch & 0xC0) != 0x80) nch++;
      if (nch <= 0) continue;
      const float per = (float)w.d / (float)nch;
      for (int k = 0; k < nch && (int)cs.size() < kMaxYrcChars; ++k) {
        cs.push_back(w.s + (int)(per * (float)k));
        cd.push_back((int)per);
      }
    }
    if ((int)cs.size() > off) li.push_back({st, off, (int)cs.size() - off});
  }
  return !cs.empty() && !lrcOut.empty();
}

static bool qq_qrc_fetch_lyric(const std::string &mid, long long songid, const std::string &title,
                               const std::string &artist, const std::string &album, int dur_s, int session) {
  if (songid <= 0 || title.empty()) return false;
  const std::string comm = qq_comm_with_session();
  if (comm.empty()) return false;
  const std::string param =
      "{\"albumName\":\"" + b64_encode(album) + "\",\"crypt\":1,\"ct\":19,\"cv\":2111,\"interval\":" +
      std::to_string(dur_s) + ",\"lrc_t\":0,\"qrc\":1,\"qrc_t\":0,\"roma\":1,\"roma_t\":0,\"singerName\":\"" +
      b64_encode(artist) + "\",\"songID\":" + std::to_string(songid) + ",\"songName\":\"" +
      b64_encode(title) + "\",\"trans\":1,\"trans_t\":0,\"type\":0}";
  const std::string body = "{\"comm\":{" + comm + "},\"request\":{\"method\":\"GetPlayLyricInfo\","
                           "\"module\":\"music.musichallSong.PlayLyricInfo\",\"param\":" + param + "}}";
  const std::string js = http_post_json("https://u.y.qq.com/cgi-bin/musicu.fcg", body);
  const std::string hex = json_str_field(js, "lyric");
  const long long qrc_t = json_ll_field(js, "qrc_t");
  if (hex.empty() || qrc_t == 0) { flog("qrc: no qrc lyric (%s)", js.substr(0, 100).c_str()); return false; }
  const std::string xml = qrc_decrypt_hex(hex);
  if (xml.empty()) { flog("qrc: decrypt failed (%zu hex)", hex.size()); return false; }
  auto lp = xml.find("LyricContent=\"");
  if (lp == std::string::npos) { flog("qrc: no LyricContent"); return false; }
  lp += 14;
  auto le = xml.find("\"/>", lp);
  if (le == std::string::npos) le = xml.find("\"", lp);
  if (le == std::string::npos) return false;
  const std::string content = xml_unescape(xml.substr(lp, le - lp));
  std::string lrc; std::vector<int32_t> cs, cd; std::vector<YrcLineInfo> li;
  if (!qrc_parse_content(content, lrc, cs, cd, li)) { flog("qrc: parse empty"); return false; }
  if (session >= 0 && session != g_song_serial.load()) { flog("qrc: stale result dropped mid=%s", mid.c_str()); return false; }
  parse_lrc_text(lrc);
  krc_publish(cs, cd, li);
  flog("local: qq qrc loaded mid=%s lines=%zu chars=%zu", mid.c_str(), li.size(), cs.size());
  const long long trans_t = json_ll_field(js, "trans_t");
  const std::string trhex = json_str_field(js, "trans");
  if (!trhex.empty() && trans_t != 0) {
    const std::string tr = qrc_decrypt_hex(trhex);
    if (!tr.empty() && (session < 0 || session == g_song_serial.load())) parse_trans_text(tr);
    flog("local: qq qrc trans %zu chars", tr.size());
  }
  return true;
}

// 用 YRC 逐字数据估算某句实际唱到多久（相对句首的毫秒）；找不到返回 -1
static int yrc_line_span_for(int lineStart) {
  if (g_yrc_ready.load() != 1) return -1;
  int best = -1, bestDiff = 1000000;
  for (int li = 0; li < g_yrc_lineCnt; ++li) {
    const int dd = std::abs(g_yrc_li[li].lineStart - lineStart);
    if (dd < bestDiff) { bestDiff = dd; best = li; }
  }
  if (best < 0 || bestDiff > 2500) return -1;
  const int off = g_yrc_li[best].off, cnt = g_yrc_li[best].cnt;
  if (cnt <= 0) return -1;
  const int last = off + cnt - 1;
  return g_yrc_cs[last] + g_yrc_cd[last] - g_yrc_li[best].lineStart;
}

bool kugou_try_krc(const std::string &title, const std::string &artist) {
  if (title.empty()) return false;
  const int my_serial = g_song_serial.load();
  auto stale = [&]() { return my_serial != g_song_serial.load(); };
  std::string q = url_encode(title + " " + artist);
  std::string js = jni_http_get("https://krcs.kugou.com/search?ver=1&man=yes&client=mobi&keyword=" +
                                q + "&duration=0&hash=");
  if (js.empty()) { flog("krc: search empty"); return false; }
  const auto cp = js.find("\"candidates\"");
  const size_t scanFrom = (cp == std::string::npos) ? 0 : cp;
  std::vector<std::pair<long long, std::string>> cands;   // id, accesskey
  size_t sp = scanFrom;
  while (cands.size() < 8) {
    auto ip = js.find("\"id\":", sp);
    if (ip == std::string::npos) break;
    ip += 5;
    std::string idv;
    while (ip < js.size() && (isdigit((unsigned char)js[ip]) || js[ip] == '\"')) {
      if (js[ip] != '\"') idv.push_back(js[ip]);
      ++ip;
    }
    auto ap = js.find("\"accesskey\":\"", ip);
    if (ap == std::string::npos) break;
    ap += 13;
    std::string ak;
    for (size_t k = ap; k < js.size(); ++k) {
      if (js[k] == '"') break;
      ak.push_back(js[k]);
    }
    if (!idv.empty() && !ak.empty()) cands.emplace_back(strtoll(idv.c_str(), nullptr, 10), ak);
    sp = ap + ak.size();
    if (cands.size() >= 8) break;
    sp = js.find("\"id\":", sp);
    if (sp == std::string::npos) break;
  }
  if (cands.empty()) { flog("krc: no candidate"); return false; }
  // 逐个尝试，取完整度最高的
  std::vector<int32_t> bestCs, bestCd;
  std::vector<YrcLineInfo> bestLi;
  std::vector<std::pair<int, std::string>> bestLines;
  for (auto &c : cands) {
    std::string dl = jni_http_get("https://krcs.kugou.com/download?ver=1&client=mobi&id=" +
                                  std::to_string(c.first) + "&accesskey=" + url_encode(c.second) +
                                  "&fmt=krc&charset=utf8");
    std::string b64c = json_str_field(dl, "content");
    if (b64c.empty()) continue;
    std::string raw2 = b64_decode(b64c);
    if (raw2.size() < 12 || raw2.compare(0, 4, "krc1") != 0) continue;
    static const unsigned char KQ_KEY2[16] = {0x40,0x47,0x61,0x77,0x5e,0x32,0x74,0x47,
                                              0x51,0x36,0x31,0x2d,0xce,0xd2,0x6e,0x69};
    std::vector<unsigned char> dec2(raw2.size() - 4);
    for (size_t i = 0; i + 4 < raw2.size(); ++i)
      dec2[i] = (unsigned char)raw2[i + 4] ^ KQ_KEY2[i % 16];
    uLongf ol = 1u << 20;
    std::vector<unsigned char> ob(ol);
    if (uncompress(ob.data(), &ol, dec2.data(), (uLong)dec2.size()) != Z_OK) continue;
    std::string kt((const char *)ob.data(), (size_t)ol);
    std::vector<int32_t> cs, cd;
    std::vector<YrcLineInfo> li;
    std::vector<std::pair<int, std::string>> lns;
    const int nch = krc_parse_to(kt, cs, cd, li, &lns);
    if (nch > (int)bestCs.size()) {
      bestCs = std::move(cs); bestCd = std::move(cd); bestLi = std::move(li);
      bestLines = std::move(lns);
    }
    if (nch > 800) break;   // 足够完整，不用再试
  }
  if (bestCs.size() < 40) { flog("krc: all candidates too short (%zu)", bestCs.size()); return false; }
  {
    // 已有整行歌词时：逐字行数太少（残缺/用户上传版）就放弃，避免出现“部分逐字”更乱
    size_t lrcN = 0;
    { std::lock_guard<std::mutex> lk(g_lrc_mu); lrcN = g_lrc.size(); }
    if (lrcN >= 10 && bestLi.size() * 100 < lrcN * 75) {
      flog("krc: incomplete (%zu/%zu lines) -> keep estimation", bestLi.size(), lrcN);
      return false;
    }
  }
  {
    // 行时间对齐校验：酷狗候选里常混着剪辑版/翻唱版的 KRC（比如《坠落》是 181s 剪辑版），
    // 行数可能一样但时间轴完全不同；要求至少 60% 的行起点与当前歌词行在 ±1.5s 内对得上
    std::lock_guard<std::mutex> lk(g_lrc_mu);
    if (g_lrc.size() >= 8 && bestLi.size() >= 3) {
      int matched = 0;
      for (auto &li : bestLi) {
        for (auto &ln : g_lrc) {
          if (std::abs(li.lineStart - ln.ms) <= 1500) { ++matched; break; }
        }
      }
      if (matched * 100 < (int)bestLi.size() * 60) {
        flog("krc: timeline mismatch (%d/%zu aligned with lrc) -> ignore", matched, bestLi.size());
        return false;
      }
    }
  }
  if (stale()) { flog("krc: stale result dropped (title=%s)", title.c_str()); return false; }
  krc_publish(bestCs, bestCd, bestLi);
  flog("krc: published %zu lines, %zu chars (title=%s)", bestLi.size(), bestCs.size(), title.c_str());
  // 网易云没有歌词时：用酷狗的行文本补歌词（文本 + 时间轴一次到位）
  {
    bool lrc_empty = false;
    { std::lock_guard<std::mutex> lk(g_lrc_mu); lrc_empty = g_lrc.empty(); }
    if (lrc_empty && bestLines.size() >= 8) {
      std::vector<LrcLine> out;
      out.reserve(bestLines.size());
      for (auto &kv : bestLines) {
        if (kv.second.empty()) continue;
        LrcLine sl; sl.ms = kv.first; sl.text = kv.second;
        out.push_back(sl);
      }
      if (out.size() >= 8) {
        { std::lock_guard<std::mutex> lk(g_lrc_mu); g_lrc.swap(out); }
        g_lyric_blank.store(false);
        flog("krc: filled %zu lyric lines from kugou", g_lrc.size());
      }
    }
  }
  return true;
}

static std::string b64_decode(const std::string &in) {
  static const int8_t T[256] = {
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
    52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
    -1,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,
    15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
    -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
    41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1};
  std::string out;
  int val = 0, bits = -8;
  for (unsigned char c : in) {
    if (T[c] == -1) continue;
    val = (val << 6) | T[c];
    bits += 6;
    if (bits >= 0) { out += (char)((val >> bits) & 0xFF); bits -= 8; }
  }
  return out;
}

// 返回 true 时 out 为解密后的音频路径，title/artist/id 提供元数据
bool ncm_decrypt_file(const std::string &inPath, std::string *outPath,
                      std::string *title, std::string *artist, long long *musicId) {
  std::FILE *f = fopen(inPath.c_str(), "rb");
  if (!f) return false;
  auto rd = [&](size_t n) {
    std::string s(n, '\0');
    size_t got = fread(&s[0], 1, n, f);
    s.resize(got);
    return s;
  };
  auto rd_u32 = [&]() -> uint32_t {
    std::string b = rd(4);
    if (b.size() < 4) return 0;
    return (uint32_t)(unsigned char)b[0] | ((uint32_t)(unsigned char)b[1] << 8) |
           ((uint32_t)(unsigned char)b[2] << 16) | ((uint32_t)(unsigned char)b[3] << 24);
  };
  std::string magic = rd(8);
  if (magic.size() < 8 || magic.compare(0, 8, std::string("CTENFDAM")) != 0) { fclose(f); flog("ncm: bad magic"); return false; }
  fseek(f, 2, SEEK_CUR);
  uint32_t keyLen = rd_u32();
  std::string keyData = rd(keyLen);
  for (auto &c : keyData) c = (char)((unsigned char)c ^ 0x64);
  static const unsigned char CORE_KEY[16] = {0x68,0x7A,0x48,0x52,0x41,0x6D,0x73,0x6F,0x35,0x6B,0x49,0x6E,0x62,0x61,0x78,0x57};
  std::string keyPlain = aes_ecb_decrypt_str(keyData, CORE_KEY);
  if (keyPlain.size() <= 17) { fclose(f); flog("ncm: key decrypt failed (%zu)", keyPlain.size()); return false; }
  std::string key = keyPlain.substr(17);
  // RC4 KSA
  unsigned char S[256];
  for (int i = 0; i < 256; ++i) S[i] = (unsigned char)i;
  int j = 0;
  for (int i = 0; i < 256; ++i) {
    j = (j + S[i] + (unsigned char)key[(size_t)i % key.size()]) & 0xFF;
    std::swap(S[i], S[j]);
  }
  // meta
  uint32_t metaLen = rd_u32();
  std::string format = "mp3";
  if (metaLen) {
    std::string metaData = rd(metaLen);
    for (auto &c : metaData) c = (char)((unsigned char)c ^ 0x63);
    std::string b64 = metaData.substr(22);
    std::string enc = b64_decode(b64);
    static const unsigned char META_KEY[16] = {0x23,0x31,0x34,0x6C,0x6A,0x6B,0x5F,0x21,0x5C,0x5D,0x26,0x30,0x55,0x3C,0x27,0x28};
    std::string plain = aes_ecb_decrypt_str(enc, META_KEY);
    if (plain.size() > 6) {
      std::string json = plain.substr(6);
      std::string t = json_str_field(json, "musicName");
      std::string fmt = json_str_field(json, "format");
      long long mid = json_ll_field(json, "musicId");
      std::string ar;
      auto ap = json.find("\"artist\":[[\"");
      if (ap != std::string::npos) {
        size_t q = ap + 12;
        while (q < json.size() && json[q] != '"') ar += json[q++];
      }
      if (title) *title = t;
      if (artist) *artist = ar;
      if (musicId) *musicId = mid;
      if (!fmt.empty()) format = fmt;
      flog("ncm: meta title='%s' artist='%s' id=%lld fmt=%s", t.c_str(), ar.c_str(), mid, format.c_str());
    }
  }
  fseek(f, 5, SEEK_CUR);
  uint32_t imageSpace = rd_u32();
  uint32_t imageSize = rd_u32();
  if (imageSize) fseek(f, (long)imageSize, SEEK_CUR);
  fseek(f, (long)imageSpace - (long)imageSize, SEEK_CUR);
  // 输出路径
  std::string base = inPath;
  size_t slash = base.rfind('/');
  if (slash != std::string::npos) base = base.substr(slash + 1);
  size_t dot = base.rfind('.');
  if (dot != std::string::npos) base = base.substr(0, dot);
  std::string dir = g_data_dir + "/ncm_cache";
  system(("mkdir -p \"" + dir + "\"").c_str());
  std::string out = dir + "/" + base + "." + format;
  std::FILE *of = fopen(out.c_str(), "wb");
  if (!of) { fclose(f); flog("ncm: cannot write %s", out.c_str()); return false; }
  // 流解密（ncmdump 的 modified RC4：stream[i] = S[(S[i]+S[(i+S[i])&0xff])&0xff]，从索引 1 开始重复）
  unsigned char stream[256];
  for (int i = 0; i < 256; ++i) stream[i] = S[(S[i] + S[(i + S[i]) & 0xFF]) & 0xFF];
  std::string buf(65536, '\0');
  size_t pos = 1;  // ncmdump 的 stream[1:]
  size_t n;
  while ((n = fread(&buf[0], 1, buf.size(), f)) > 0) {
    for (size_t k = 0; k < n; ++k) {
      buf[k] = (char)((unsigned char)buf[k] ^ stream[pos & 0xFF]);
      ++pos;
    }
    fwrite(buf.data(), 1, n, of);
  }
  fclose(of);
  fclose(f);
  *outPath = out;
  flog("ncm: decrypted -> %s", out.c_str());
  return true;
}

// 切歌瞬间立刻清空歌词（避免旧歌词残留；解析线程随后会重新填充）
static void clear_lyrics_now() {
  { std::lock_guard<std::mutex> lk(g_lrc_mu); g_lrc.clear(); }
  { std::lock_guard<std::mutex> lk(g_trans_mu); g_trans_lines.clear(); }
  g_yrc_ready.store(0);
  g_lyric_blank.store(true);
}


// NCM 歌曲（已知网易云 id）如果只有普通 LRC、没有 YRC 逐字，就用 QQ QRC 试试（坠落、Letting Go 等）
static bool qq_try_qrc_for_ncm(const std::string &title, const std::string &artist, int localDur, int session) {
  if (title.empty()) return false;
  auto norm = [](std::string s) {
    std::string o;
    for (unsigned char c : s) {
      if (c < 0x80 && (c == ' ' || c == '(' || c == ')' || c == '-' || c == '.' || c == ',' ||
                       c == '\'' || c == '"' || c == '!' || c == '?' || c == '&' || c == '/')) continue;
      o.push_back((char)c);
    }
    return o;
  };
  auto strip_parens = [](std::string s) {
    const char *pairs[4][2] = {{"(", ")"}, {"（", "）"}, {"[", "]"}, {"【", "】"}};
    for (auto &pr : pairs) {
      const std::string op = pr[0], cl = pr[1];
      for (;;) {
        auto a = s.find(op);
        if (a == std::string::npos) break;
        auto b = s.find(cl, a + op.size());
        if (b == std::string::npos) break;
        s.erase(a, b - a + cl.size());
      }
    }
    return s;
  };
  auto has_variant = [](const std::string &s) {
    static const char *kw[] = {"演唱会", "现场", "Live", "live", "LIVE", "DJ", "dj", "Remix", "remix",
                               "伴奏", "纯音乐", "翻唱", "Cover", "cover", "加速", "慢速", "降调",
                               "升调", "片段", "试听", "铃声", "演奏", "钢琴版", "吉他版"};
    for (auto k : kw) if (s.find(k) != std::string::npos) return true;
    return false;
  };
  std::string js = jni_http_get("https://c.y.qq.com/soso/fcgi-bin/client_search_cp?w=" +
                                url_encode(title + " " + artist) + "&format=json&p=1&n=8");
  auto sp = js.find("\"song\"");
  if (sp == std::string::npos) sp = 0;
  auto lp = js.find("\"list\"", sp);
  if (lp == std::string::npos) return false;
  auto lb = js.find('[', lp);
  if (lb == std::string::npos) return false;
  std::string best_mid, best_name, best_artist, best_album;
  long long best_songid = 0;
  int best_dur = 0, best_score = -1;
  bool have_lrc = false;
  { std::lock_guard<std::mutex> lk(g_lrc_mu); have_lrc = !g_lrc.empty(); }
  int depth = 1; bool in_str = false, esc = false; size_t obj_start = 0;
  for (size_t i = lb + 1; i < js.size(); ++i) {
    const char c = js[i];
    if (in_str) {
      if (esc) esc = false;
      else if (c == '\\') esc = true;
      else if (c == '"') in_str = false;
      continue;
    }
    if (c == '"') { in_str = true; continue; }
    if (c == '{') { if (depth == 1) obj_start = i; ++depth; }
    else if (c == '[') ++depth;
    else if (c == '}') {
      if (depth == 2) {
        const std::string obj = js.substr(obj_start, i - obj_start + 1);
        const std::string mid = json_str_field(obj, "songmid");
        const std::string name = json_str_field(obj, "songname");
        std::string ar;
        auto sp2 = obj.find("\"singer\"");
        if (sp2 != std::string::npos) {
          auto lb2 = obj.find('[', sp2);
          if (lb2 != std::string::npos) {
            size_t p = lb2;
            for (;;) {
              auto np = obj.find("\"name\":\"", p);
              if (np == std::string::npos) break;
              np += 8;
              std::string raw_nm;
              for (size_t k = np; k < obj.size(); ++k) {
                if (obj[k] == '\\' && k + 1 < obj.size()) { raw_nm += obj[k]; raw_nm += obj[++k]; continue; }
                if (obj[k] == '"') break;
                raw_nm += obj[k];
              }
              const std::string nm = json_unescape(raw_nm);
              if (!nm.empty()) { if (!ar.empty()) ar += "/"; ar += nm; }
              p = np + raw_nm.size() + 1;
            }
          }
        }
        const long long sid = json_ll_field(obj, "songid");
        const int dur_s = json_int_field(obj, "interval");
        const std::string album = json_str_field(obj, "albumname");
        if (!mid.empty() && !name.empty()) {
          const std::string nt = norm(strip_parens(title)), nr = norm(strip_parens(name));
          if (!nt.empty() && !nr.empty()) {
            const bool title_exact = (nr == nt);
            if (title_exact || nr.find(nt) != std::string::npos || nt.find(nr) != std::string::npos) {
              int sc = title_exact ? 40 : 25;
              const std::string na = norm(artist), car = norm(ar);
              if (!na.empty() && !car.empty()) {
                if (car.find(na) != std::string::npos || na.find(car) != std::string::npos) sc += 30;
                else if (title_exact) sc -= 15;
                else sc -= 1000;
              }
              if (has_variant(name) && !has_variant(title)) sc -= 60;
              if (dur_s > 0 && localDur > 1000) {
                const int diff = std::abs(dur_s * 1000 - localDur);
                if (diff <= 3000) sc += 40;
                else if (diff <= 8000) sc += 20;
                else if (diff <= 15000) sc += 5;
                else sc -= 30;
                // 已有网易云歌词（同一首歌 id，更贴合本地时长）时，明显不同时长的 QQ 版本（如 284s vs 292s）不要覆盖
                if (have_lrc && diff > 3000) {
                  flog("qq(ncm): skip mid=%s dur diff %d ms (keep netease lrc)", mid.c_str(), diff);
                  sc = -1000;
                }
              }
              flog("qq(ncm): cand mid=%s name='%s' artist='%s' dur=%ds score=%d",
                   mid.c_str(), name.c_str(), ar.c_str(), dur_s, sc);
              if (sc > best_score) {
                best_score = sc; best_mid = mid; best_songid = sid; best_name = name;
                best_artist = ar; best_album = album; best_dur = dur_s;
              }
            }
          }
        }
      }
      --depth;
    } else if (c == ']') {
      --depth;
      if (depth <= 0) break;
    }
  }
  if (best_score < 50 || best_mid.empty()) return false;
  if (qq_qrc_fetch_lyric(best_mid, best_songid, best_name, best_artist, best_album, best_dur, session)) {
    flog("ncm: qq qrc chosen mid=%s score=%d", best_mid.c_str(), best_score);
    return true;
  }
  return false;
}

void play_local_ncm(const std::string &path) {
  clear_lyrics_now();
  g_lyric_reset.store(true);
  g_song_serial.fetch_add(1);
  const int my_serial = g_song_serial.load();
  g_audio_finished.store(false);
  std::thread([path, my_serial] {
    auto stale = [&]() { return my_serial != g_song_serial.load(); };
    std::string out;
    std::string title, artist;
    long long mid = 0;
    if (!ncm_decrypt_file(path, &out, &title, &artist, &mid)) return;
    if (stale()) { flog("ncm: stale decrypt dropped"); return; }
    g_local_audio_path = out;
    g_stream_mode.store(false);
    // 先切歌开始播放：不等歌词的网络请求（上一首/下一首立刻生效）
    g_audio_started.store(false);
    g_paused.store(false);
    g_pos_ms.store(0);
    g_switch_req.store(g_song_idx.load() >= 0 ? g_song_idx.load() : 0);
    g_audio_cmd.store(2);
    {
      extern std::atomic<bool> g_audio_thread_alive;
      extern void audio_thread();
      if (!g_audio_thread_alive.load()) std::thread(audio_thread).detach();
    }
    {
      std::string t = title;
      if (!artist.empty()) t += " - " + artist;
      if (t.empty()) {
        t = out;
        size_t sl = t.rfind('/'); if (sl != std::string::npos) t = t.substr(sl + 1);
        size_t dt2 = t.rfind('.'); if (dt2 != std::string::npos) t = t.substr(0, dt2);
      }
      set_now_title(t);
    }
    flog("ncm: play %s", out.c_str());
    // 歌词异步加载（不阻塞切歌）
    if (mid > 0) {
      std::string trans;
      std::string lyr = g_online_lyrics.load() ? fetch_netease_lyric(mid, &trans, my_serial) : std::string();
      if (stale()) { flog("ncm: stale lyric dropped id=%lld", mid); return; }
      if (!lyr.empty() && g_yrc_ready.load() != 1) parse_lrc_text(lyr);   // YRC 已重建行时保留 YRC 行时间
      if (!trans.empty()) parse_trans_text(trans);
      flog("ncm: lyric by id=%lld", mid);
      request_cover(mid);
      if (g_online_lyrics.load() && !title.empty() && !stale()) {
        // 即使网易云有 YRC 也试试 QQ 官方 QRC（逐字更准）；helper 只接受与本地时长差 <=3s 的 QQ 版本
        const int ldur = local_audio_duration_ms(out);
        qq_try_qrc_for_ncm(title, artist, ldur, my_serial);
        if (stale()) return;
      }
      if (g_online_lyrics.load() && g_yrc_ready.load() == 0 && !stale()) kugou_try_krc(title, artist);
    } else if (!title.empty()) {
      std::string q = url_encode(title + " " + artist);
      std::string js = jni_http_get("https://music.163.com/api/search/get?s=" + q + "&type=1&offset=0&limit=1");
      if (stale()) return;
      long long id = json_ll_field(js, "id");
      if (id > 0) {
        std::string trans;
        std::string lyr = g_online_lyrics.load() ? fetch_netease_lyric(id, &trans, my_serial) : std::string();
        if (stale()) { flog("ncm: stale title lyric dropped id=%lld", id); return; }
        if (!lyr.empty() && g_yrc_ready.load() != 1) parse_lrc_text(lyr);   // YRC 已重建行时保留 YRC 行时间
        if (!trans.empty()) parse_trans_text(trans);
      }
      if (g_online_lyrics.load() && !stale()) {
        const int ldur = local_audio_duration_ms(out);
        qq_try_qrc_for_ncm(title, artist, ldur, my_serial);
        if (stale()) return;
      }
      if (g_online_lyrics.load() && g_yrc_ready.load() == 0 && !stale()) kugou_try_krc(title, artist);
    }
  }).detach();
}

struct LSlot {
  std::string text;
  float x = 0, y = 0, z = 0;
  float bx = 1, by = 0, bz = 0;    // 3D 基线方向（单位向量）
  float scale = 1.0f;
  float phase = 0.0f;
  int start_ms = 0, end_ms = 0;
  int est_ms = 0;                   // 估算演唱时长（用于逐字高亮进度）
  bool active = false;
};

// 平滑播放位置：MediaPlayer 位置约每 120ms 才刷新一次，
// 在两次采样之间按经过时间补齐，让文闪 / 逐字高亮按帧平滑推进。
static int smooth_play_pos_ms() {
  const int raw = g_pos_ms.load();
  const long long samp = g_pos_sample_mono.load();
  static bool init = false;
  static double off = 0.0;          // 播放位置 - 墙上时钟(ms) 的平滑偏移
  static bool prev_paused = false;
  const long long now = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
  const bool paused = g_paused.load();
  if (raw <= 0 || samp <= 0) { init = false; off = 0.0; prev_paused = paused; return raw > 0 ? raw : 0; }
  if (paused) {
    off = (double)raw - (double)now;
    init = true; prev_paused = true;
    return raw;
  }
  if (!init || prev_paused) {
    init = true; prev_paused = false;
    off = (double)raw - (double)samp;
    const long long p = raw + (now - samp);
    return (int)(p < 0 ? 0 : p);
  }
  // 每次采样后按墙钟外推：est = raw + (now - samp)；再用平滑偏移吸收采样抖动/音频延迟
  const double est = (double)raw + (double)(now - samp);
  const double target_off = est - (double)now;
  double d = target_off - off;
  if (std::fabs(d) > 500.0) off = target_off;        // seek / 切歌：直接对齐
  else {
    d = std::fmax(-30.0, std::fmin(30.0, d));
    off += d * 0.35;                                  // 每帧最多修正 ~10ms，避免可见跳变
  }
  const long long out = (long long)((double)now + off);
  return (int)(out < 0 ? 0 : out);
}

// 歌词逐字宽度估算（单位 em）：按字符实际宽窄区分，避免英文字母互相重叠
static float lyric_char_w(const char *p) {
  const unsigned char c = (unsigned char)*p;
  if (c >= 0xF0) return 1.0f;
  if (c >= 0xE0) return 1.0f;
  if (c >= 0xC0) return 0.86f;
  switch (c) {
    case ' ': return 0.30f;
    case 'i': case 'l': case 'I': case '1': case '!': case '.': case ',': case ':':
    case ';': case '|': case '\'': case '`': return 0.30f;
    case 'j': case 't': case 'f': case 'r': case '(': case ')': case '[': case ']':
    case '{': case '}': case '-': case 'J': return 0.40f;
    case 'm': case 'w': case 'M': case 'W': return 0.88f;
    default: break;
  }
  if (c >= 'A' && c <= 'Z') return 0.66f;
  if (c >= '0' && c <= '9') return 0.58f;
  return 0.58f;
}

void draw_loop() {
  uint64_t n = 0;
  bool anchor_set = false, auto_paused = false;
  LSlot cur, prev;
  static size_t last_idx = (size_t)-1;
  int invalid_since = 0;
  bool in_world_local = false;
  std::srand((unsigned)std::chrono::steady_clock::now().time_since_epoch().count());
  auto next_frame = std::chrono::steady_clock::now();
  while (g_running.load(std::memory_order_relaxed)) {
    nm_progress_tick();
    if (!g_module_id.empty()) {
      auto s = pl::modmenu::getHudSurfaceSize();
      std::vector<pl::modmenu::DrawCommand> cmds;
        {
          extern std::atomic<bool> g_audio_thread_alive;
          if (g_audio_finished.load() && !g_audio_thread_alive.load()) {
            g_audio_finished.store(false);
            const int lc = g_local_cur.load();
            const int pm = g_play_mode.load();
            int lc2 = lc;
            if (!g_local_tracks.empty() && lc2 >= (int)g_local_tracks.size()) lc2 = 0;
            if (!g_local_tracks.empty() && lc2 >= 0) {
              const int lc = lc2;
              const int n = (int)g_local_tracks.size();
              int nx = lc + 1;
              if (pm == 1) nx = lc;                                   // 单曲循环
              else if (pm == 2) { nx = std::rand() % n; }             // 随机
              nx %= n;
              flog("auto: next local idx=%d (mode=%d)", nx, pm);
              play_local_track(nx);
            } else {
              int nx = g_song_idx.load() + 1;
              if (pm == 1) nx = g_song_idx.load();
              else if (pm == 2) nx = std::rand() % kSongCount;
              g_switch_req.store(nx % kSongCount);
              flog("auto: next playlist (mode=%d)", pm);
            }
          }
        }
      if (s.width > 0) {
        CameraSnapshot cs{};
        const int now_ms = (int)std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        const float now_s = now_ms / 1000.0f;
        static int last_serial = 0;
        const int serial_now = g_song_serial.load();
        if (serial_now != last_serial) {
          last_serial = serial_now;
          prev = LSlot{};
          cur = LSlot{};
          last_idx = (size_t)-1;
          anchor_set = false;
          g_lyric_blank.store(true);
        }
        if (g_lyric_reset.exchange(false)) {
          // 注意：不在这里清 g_lrc（解析线程可能已经填好了新歌词，清了会变成没歌词）
          g_lyric_blank.store(true);
          prev = LSlot{};
          cur = LSlot{};
          last_idx = (size_t)-1;
          anchor_set = false;
        }
        if (s.width == 0 && g_in_world.load()) {
          if (g_in_world.exchange(false)) {
            flog("world: hud gone -> stop music");
            if (g_audio_started.load() && !g_paused.load()) {
              g_audio_cmd.store(1);
              auto_paused = true;
              flog("auto stop on hud gone");
            }
          }
        }
        if (!read_camera(cs)) {
          if (invalid_since == 0) invalid_since = now_ms;
          if (now_ms - invalid_since > 2000) {
            if (g_in_world.exchange(false)) {
              flog("world: left -> stop music");
              // 回到标题/退出世界：停止播放（相机持续失效 2 秒才判定，切维度不会误停）
              if (g_audio_started.load() && !g_paused.load()) {
                g_audio_cmd.store(1);
                auto_paused = true;
                flog("auto stop on world exit");
              }
            }
            anchor_set = false;
            last_idx = (size_t)-1;
            cur.active = prev.active = false;
          }
        } else {
          invalid_since = 0;
          if (!g_in_world.load() && g_inst.load()) { g_in_world.store(true); flog("world: entered"); }

          const float cx = cs.world[12], cy = cs.world[13], cz = cs.world[14];
          int pos = smooth_play_pos_ms();
          if (pos < 0) pos = now_ms % 1000000;
          pos += g_lyric_sync_ms.load();   // 歌词同步校准
          if (pos < 0) pos = 0;

          {
            static uint64_t dbg_n = 0;
            static int dbg_last_pos = -999;
            if (++dbg_n % 120 == 0 && std::abs(pos - dbg_last_pos) > 300) {
              dbg_last_pos = pos;
              flog("lyr: pos=%d idx=%ld lines=%zu blank=%d started=%d paused=%d",
                   pos, (long)(g_lrc.empty() ? -1 : (long long)lrc_index(pos)), g_lrc.size(),
                   (int)g_lyric_blank.load(), (int)g_audio_started.load(), (int)g_paused.load());
            }
          }
          {
          std::string curText; int curMs = 0; int nextMs = 0; size_t lrcSize = 0;
          size_t curIdx = (size_t)-1;
          {
            std::lock_guard<std::mutex> lk(g_lrc_mu);
            lrcSize = g_lrc.size();
            if (lrcSize > 0) {
              // 整句提前 260ms 出现：让观众先看到词再唱到（逐字高亮仍按真实时间）
              curIdx = lrc_index_nolock(pos + g_line_lead.load());
              if (curIdx != (size_t)-1) {
                curText = g_lrc[curIdx].text;
                curMs = g_lrc[curIdx].ms;
                nextMs = (curIdx + 1 < lrcSize) ? g_lrc[curIdx + 1].ms : 0;
              }
            }
          }
          if (lrcSize > 0) {
            const size_t idx = curIdx;
            if (idx == (size_t)-1) {
              // 还没到第一句（或间奏空白）：清空当前显示
              if (cur.active) { last_idx = (size_t)-1; cur = LSlot{}; prev = LSlot{}; }
            } else if (idx != last_idx) {
              last_idx = idx;
              prev = cur;
              // 间奏后不要显示上一句残影（间隔过大直接丢弃 prev）
              if (curMs - prev.start_ms > 1500) prev = LSlot{};
              cur = LSlot{};
              cur.text = curText;
              cur.start_ms = curMs;
              if (g_show_flash.load()) build_flash(cur.text, cur.start_ms, s.width, s.height);
              {
                // 估算这句实际唱完的时间：字数 * 300ms + 1s
                size_t chars_n = 0;
                for (unsigned char ch : cur.text) if ((ch & 0xC0) != 0x80) ++chars_n;
                int est = (int)(chars_n * (size_t)g_pace_ms.load() + 250);
                if (est < 1000) est = 1000;
                if (est > 15000) est = 15000;
                {
                  // 有逐字数据时用真实的句尾时间，避免慢歌/长停顿句被平均语速误判而提前淡出
                  const int sp = yrc_line_span_for(curMs);
                  if (sp > 0 && sp + 500 > est) est = std::min(sp + 500, 15000);
                }
                cur.est_ms = est;
                const int next_start = nextMs > 0 ? nextMs : cur.start_ms + est;
                // 只有下一句离得非常远（真间奏）才提前清空，慢歌不误杀
                if (next_start - cur.start_ms > est * 2)
                  cur.end_ms = cur.start_ms + est;
                else
                  cur.end_ms = next_start;
                if (cur.text.empty()) cur.end_ms = cur.start_ms;   // 空白标记行：立刻清空
              }
              const float fx = -cs.world[8], fy = -cs.world[9], fz = -cs.world[10];
              const float yaw0 = std::atan2(fx, fz);
              const float pitch0 = std::asin(std::fmax(-1.0f, std::fmin(1.0f, fy)));
              const float yaw = yaw0 + ((std::rand() % 61) - 30) * 0.0174533f;
              const float pitch = std::fmax(-1.0f, std::fmin(1.0f,
                  pitch0 + ((std::rand() % 25) - 12) * 0.0174533f));
              static const float kPosDist[3] = {-1.6f, 0.0f, 2.2f};
              static const float kPosH[3] = {0.8f, 0.0f, -1.0f};
              const int posIdx = g_lyric_pos.load() % 3;
              const float dist = 6.0f + (float)(std::rand() % 4) + kPosDist[posIdx];
              const float dx = std::sin(yaw) * std::cos(pitch);
              const float dy = std::sin(pitch);
              const float dz = std::cos(yaw) * std::cos(pitch);
              cur.x = cx + dx * dist;
              cur.y = cy + dy * dist + 0.25f + kPosH[posIdx];
              cur.z = cz + dz * dist;
              // 随机 3D 倾斜基线（平面内倾斜 + 纵深倾斜）
              const float a = ((std::rand() % 7) - 3) * 0.0174533f;
              const float b = ((std::rand() % 9) - 4) * 0.0174533f;
              const float Rx = cs.world[0], Ry = cs.world[1], Rz = cs.world[2];
              const float Ux = cs.world[4], Uy = cs.world[5], Uz = cs.world[6];
              const float Fx = -cs.world[8], Fy = -cs.world[9], Fz = -cs.world[10];
              float bxv = Rx * std::cos(a) + Ux * std::sin(a) + Fx * std::sin(b);
              float byv = Ry * std::cos(a) + Uy * std::sin(a) + Fy * std::sin(b);
              float bzv = Rz * std::cos(a) + Uz * std::sin(a) + Fz * std::sin(b);
              const float len = std::sqrt(bxv * bxv + byv * byv + bzv * bzv);
              if (len > 1e-4f) { cur.bx = bxv / len; cur.by = byv / len; cur.bz = bzv / len; }
              cur.scale = 0.90f + (float)(std::rand() % 21) / 100.0f;
              cur.phase = (float)(std::rand() % 628) / 100.0f;
              cur.active = true;
              anchor_set = true;
              g_world_ready.store(true);
              flog("line %zu anchor=(%.2f,%.2f,%.2f) tilt(a=%.1f b=%.1f)",
                   idx, cur.x, cur.y, cur.z, a * 57.2958f, b * 57.2958f);
            }
          }
          }
          if (!anchor_set && !g_lyric_blank.load()) {
            cur.text = "Dango Music";
            cur.x = cx; cur.y = cy + 0.6f; cur.z = cz;
            cur.start_ms = 0; cur.end_ms = 999999; cur.active = true;
            anchor_set = true;
          }

          uint32_t th_sung = 0x6FE7FFu, th_glow = 0x00FFD0u, th_ung = 0xF2F2F2u, th_tr = 0xBFE9DFu;
          const bool th_rainbow = g_lyric_theme.load() == 5;
          switch (g_lyric_theme.load()) {
            case 1: th_sung = 0xFF9BD2u; th_glow = 0xFF6EC7u; th_ung = 0xF7EAF5u; th_tr = 0xFFD1E8u; break;
            case 2: th_sung = 0xFFC46Bu; th_glow = 0xFF9E3Du; th_ung = 0xFFF6E6u; th_tr = 0xFFD9A8u; break;
            case 3: th_sung = 0x7BFFC4u; th_glow = 0x2FE08Fu; th_ung = 0xF0FFF8u; th_tr = 0xB8F5D9u; break;
            case 4: th_sung = 0xFFFFFFu; th_glow = 0xAAAAAAu; th_ung = 0xF2F2F2u; th_tr = 0xC8C8C8u; break;
            default: break;
          }
          // 每槽弹簧偏移（维持 stayOnScreen / 近似 above-ground）
          static std::mutex s_off_mu;
          static std::unordered_map<long long, std::pair<float,float>> s_offs;
          static std::unordered_map<long long, std::pair<float,float>> s_tilts;  // angle, velocity
          static float s_last_t = 0.0f;
          auto render_slot = [&](const LSlot &slot, float alpha, float rise, float sc,
                                 bool allow_highlight, bool dim) {
            if (!slot.active || alpha <= 0.01f) return;
            if (!std::isfinite(cs.proj[5]) || cs.proj[5] <= 0.001f || cs.proj[5] > 100.0f) return;
            struct Ch { const char *p; int len; float w; };
            std::vector<Ch> chars;
            float units = 0;
            for (const char *p = slot.text.c_str(); *p;) {
              unsigned char c = (unsigned char)*p;
              int len = 1; float w = lyric_char_w(p);
              if (c >= 0xF0) len = 4;
              else if (c >= 0xE0) len = 3;
              else if (c >= 0xC0) len = 2;
              chars.push_back({p, len, w});
              units += w; p += len;
            }
            const int nchars = (int)chars.size();
            float frac = 0.0f;
            float hlDurMs = 1.0f;
            if (allow_highlight) {
              // 分母取 min(下一句间隔, 估算演唱时长)：让高亮跟“唱”同步，
              // 而不是跟两句之间的间隔同步（间隔往往比唱得长/短）
              // 没有逐字数据时：按本曲平均语速估算本句演唱时长，并用本句窗口封顶（短句长句速度一致）
              float d = (float)(slot.end_ms - slot.start_ms);
              if (slot.est_ms > 0 && (float)slot.est_ms < d) d = (float)slot.est_ms;
              hlDurMs = d > 1.0f ? d : 1.0f;
              frac = d > 1.0f ? (float)(pos - slot.start_ms) / d : 0.0f;
              frac = std::fmax(0.0f, std::fmin(1.0f, frac));
            }
            // 逐字时间：只读固定数组，不加锁不分配
            int yrcOff = -1, yrcCnt = 0, yrcLineStart = 0;
            if (allow_highlight && g_yrc_ready.load() == 1) {
              int bestDiff = 1000000;
              for (int li = 0; li < g_yrc_lineCnt; ++li) {
                const int dd2 = std::abs(g_yrc_li[li].lineStart - slot.start_ms);
                if (dd2 < bestDiff) { bestDiff = dd2; yrcOff = g_yrc_li[li].off; yrcCnt = g_yrc_li[li].cnt; yrcLineStart = g_yrc_li[li].lineStart; }
              }
              // 逐字来源（酷狗）与歌词时间轴（网易云）可能有几百毫秒差异，放宽到 2.5 秒并按相对时间对齐
              if (bestDiff > 2500) { yrcOff = -1; yrcCnt = 0; }
            }
            auto cpAt = [&](int i) -> float {
              if (yrcOff >= 0 && i >= 0 && i < yrcCnt && yrcOff + i < kMaxYrcChars) {
                // 用“句内相对时间”对齐：pos 相对本句开始，与逐字时间轴相对本句开始比较
                const float relPos = (float)(pos - slot.start_ms) + 30.0f;   // 逐字已很准，只留很小提前量
                const float stRel = (float)(g_yrc_cs[yrcOff + i] - yrcLineStart);
                const float du2 = std::fmax(1.0f, (float)g_yrc_cd[yrcOff + i]);
                if (relPos + 400.0f < stRel) return 0.0f;   // 还没到（避免上一句的逐字被误用）
                return std::fmax(0.0f, std::fmin(1.0f, (relPos - stRel) / du2));
              }
              return std::fmax(0.0f, std::fmin(1.0f, frac * (float)nchars - (float)i));
            };
            // 该字“开始演唱”至今的毫秒数（未开始为负）—— 文闪样式用
            auto charAge = [&](int i) -> float {
              if (yrcOff >= 0 && i >= 0 && i < yrcCnt && yrcOff + i < kMaxYrcChars) {
                const float relPos = (float)(pos - slot.start_ms) + 30.0f;
                return relPos - (float)(g_yrc_cs[yrcOff + i] - yrcLineStart);
              }
              return ((float)pos - (float)slot.start_ms - hlDurMs * ((float)i / std::fmax(1.0f, (float)nchars))) ;
            };
            float world_per_unit = 0.40f * slot.scale * sc * ((float)g_lyric_scale.load() / 100.0f);
            // 每帧从当前相机计算文字基线（billboard），避免缓存基向量在服务器世界退化导致叠字
            float bbx = 0.0f, bby = 0.0f, bbz = 0.0f, bby2 = 0.0f, bbx2 = 0.0f, bbz2 = 0.0f;
            {
              float rx = cs.world[0], ry = cs.world[1], rz = cs.world[2];
              float ux = cs.world[4], uy = cs.world[5], uz = cs.world[6];
              auto nrm = [](float &ax, float &ay, float &az) {
                const float len = std::sqrt(ax * ax + ay * ay + az * az);
                if (!(len > 1e-4f) || !std::isfinite(len)) { ax = 1; ay = 0; az = 0; return; }
                ax /= len; ay /= len; az /= len;
              };
              nrm(rx, ry, rz);
              nrm(ux, uy, uz);
              const float tiltA = std::sin(slot.phase * 1.7f) * 0.05f;
              bbx = rx + ux * tiltA; bby = ry + uy * tiltA; bbz = rz + uz * tiltA;
              bbx2 = ux - rx * tiltA; bby2 = uy - ry * tiltA; bbz2 = uz - rz * tiltA;
              nrm(bbx, bby, bbz);
              nrm(bbx2, bby2, bbz2);
            }
            // 单行自适应：句子太长时缩小字号，保证不出屏
            {
              float sxm = 0, sym = 0, dm = 0;
              if (project_point(cs, slot.x, slot.y + rise, slot.z, s.width, s.height, sxm, sym, dm) && dm > 1.0f) {
                const float px_per_world_c = (cs.proj[5] * s.height * 0.5f) / dm;
                const float lineW = units * world_per_unit * px_per_world_c;
                const float limit = s.width * 0.82f;
                if (lineW > limit && lineW > 1.0f) {
                  float k = limit / lineW;
                  if (k < 0.42f) k = 0.42f;
                  world_per_unit *= k;
                }
              }
            }
            // 长句拆两行
            int rows = 1, split = nchars;
            // 长句自动换行（开关控制）
            float rowUnits[2] = {0, 0};
            for (int k = 0; k < nchars; ++k) rowUnits[k < split ? 0 : 1] += chars[(size_t)k].w;
            // 弹簧偏移：屏幕空间越界拉回
            float offx = 0.0f, offy = 0.0f;
            {
              float sx0 = 0, sy0 = 0, depth0 = 0;
              if (project_point(cs, slot.x, slot.y + rise, slot.z, s.width, s.height, sx0, sy0, depth0)) {
                const float mx = s.width * 0.10f, my = s.height * 0.14f;
                float tx = 0.0f, ty = 0.0f;
                if (sx0 < mx) tx = mx - sx0;
                else if (sx0 > s.width - mx) tx = (s.width - mx) - sx0;
                if (sy0 < my) ty = my - sy0;
                else if (sy0 > s.height - my) ty = (s.height - my) - sy0;
                // 只在“接近边缘”时轻拉；离得远说明镜头转开了，不硬拽（否则整行会平移出画面）
                if (std::fabs(tx) > s.width * 0.22f) tx = 0.0f;
                if (std::fabs(ty) > s.height * 0.22f) ty = 0.0f;
                tx = std::fmax(-s.width * 0.25f, std::fmin(s.width * 0.25f, tx));
                ty = std::fmax(-s.height * 0.25f, std::fmin(s.height * 0.25f, ty));
                const float dt = std::fmax(0.0f, std::fmin(0.1f, now_s - s_last_t));
                std::lock_guard<std::mutex> lk(s_off_mu);
                if (n % 600 == 0) {   // 每 10 秒清理 2 分钟前的旧槽位
                  for (auto it2 = s_offs.begin(); it2 != s_offs.end();) {
                    if (it2->first < (long long)slot.start_ms - 120000) it2 = s_offs.erase(it2);
                    else ++it2;
                  }
                  for (auto it2 = s_tilts.begin(); it2 != s_tilts.end();) {
                    if (it2->first < (long long)slot.start_ms - 120000) it2 = s_tilts.erase(it2);
                    else ++it2;
                  }
                }
                auto &st = s_offs[(long long)slot.start_ms];
                const float k2 = std::fmin(1.0f, dt * 22.0f);
                st.first += (tx - st.first) * k2;
                st.second += (ty - st.second) * k2;
                offx = st.first; offy = st.second;
              }
            }
            // Dango 式：倾斜角用弹簧回正到 0（生成时略歪，慢慢扶正）
            float tilt = 0.0f;
            {
              const float dt = std::fmax(0.0f, std::fmin(0.1f, now_s - s_last_t));
              std::lock_guard<std::mutex> lk(s_off_mu);
              auto it = s_tilts.find((long long)slot.start_ms);
              if (it == s_tilts.end()) {
                const float rnd0 = (float)((slot.start_ms * 2654435761u >> 8) & 0xFF) / 255.0f;
                it = s_tilts.emplace((long long)slot.start_ms,
                                     std::make_pair((rnd0 * 2.0f - 1.0f) * 0.05f, 0.0f)).first;
              }
              float &ang = it->second.first;
              // 稳定的指数衰减（避免弹簧显式积分在掉帧时过冲）
              ang *= std::exp(-dt * 5.0f);
              if (std::fabs(ang) < 1e-4f) ang = 0.0f;
              tilt = ang + 0.012f * std::sin(now_s * 0.7f + slot.phase);
            }
            int idxc = 0;
            float px0 = 0, py0 = 0;
            for (int row = 0; row < rows; ++row) {
              const int rs = row == 0 ? 0 : split;
              const int re = row == 0 ? split : nchars;
              float cursor = -rowUnits[row] * 0.5f;
              for (int k = rs; k < re; ++k) {
                const Ch &chd = chars[(size_t)k];
                static const float kLetterSp[3] = {0.95f, 1.12f, 1.32f};
                const float ls = kLetterSp[g_lyric_spacing.load() % 3];
                const float cu = (cursor + chd.w * 0.5f) * ls;
                const float wx = slot.x + bbx * cu * world_per_unit + 0.04f * std::sin(now_s * 0.8f + slot.phase);
                const float wy = slot.y + bby * cu * world_per_unit + rise +
                                 0.03f * std::sin(now_s * 1.1f + slot.phase);
                const float wz = slot.z + bbz * cu * world_per_unit;
                float sx, sy, depth;
                if (project_point(cs, wx, wy, wz, s.width, s.height, sx, sy, depth)) {
                  const float px_per_world = (cs.proj[5] * s.height * 0.5f) / depth;
                  const float glyph = world_per_unit * px_per_world;
                  if (glyph > 3.0f && glyph < 800.0f) {
                    sx += offx; sy += offy;
                    {
                      const bool sung0 = !allow_highlight || (cpAt(idxc) > 0.02f);
                      if (sung0)
                        sy += tilt * ((float)idxc - (float)nchars * 0.5f) * glyph * 0.30f;
                    }
                    { static const float kRowGap[3] = {1.05f, 1.40f, 1.90f}; if (row > 0) sy += glyph * kRowGap[g_lyric_spacing.load() % 3]; }
                    const float gx = sx - glyph * chd.w * 0.5f;
                    const float gy = sy - glyph * 0.55f;
                    const uint32_t af = (uint32_t)(std::fmax(0.0f, std::fmin(1.0f, alpha)) * 255.0f + 0.5f);
                    uint32_t a_glow1 = af / 8, a_glow2 = af / 5;
                    if (allow_highlight && (pos - slot.start_ms) < 160) { a_glow1 = af / 3; a_glow2 = af / 2; }
                    const int style = g_lyric_style.load();
                    const bool sung = allow_highlight && (cpAt(idxc) > 0.02f);
                    uint32_t rgb = sung ? th_sung : th_ung;
                    if (allow_highlight && !dim) {
                      const float k3 = cpAt(idxc);
                      const int r0 = (th_ung >> 16) & 0xFF, g0 = (th_ung >> 8) & 0xFF, b0 = th_ung & 0xFF;
                      const int r1 = (th_sung >> 16) & 0xFF, g1 = (th_sung >> 8) & 0xFF, b1 = th_sung & 0xFF;
                      rgb = ((uint32_t)(r0 + (r1 - r0) * k3) << 16) | ((uint32_t)(g0 + (g1 - g0) * k3) << 8) |
                            (uint32_t)(b0 + (b1 - b0) * k3);
                    }
                    if (dim) rgb = 0xC8C8C8u;
                    std::string_view ch(chd.p, (size_t)chd.len);
                    float gx2 = gx, gy2 = gy, glyph2 = glyph;
                    uint32_t a_glow1b = a_glow1, a_glow2b = a_glow2;
                    uint32_t glow_rgb = th_glow;
                    if (th_rainbow) {
                      const float hue = fmodf(now_s * 0.28f + (float)idxc * 0.045f + slot.phase * 0.1f, 1.0f);
                      const float h6 = hue * 6.0f;
                      const int hi = (int)h6;
                      const float f2 = h6 - (float)hi;
                      const float v = 0.95f, s2 = 0.85f;
                      float r = 0, g = 0, b = 0;
                      const float p2 = v * (1 - s2), q = v * (1 - s2 * f2), t2 = v * (1 - s2 * (1 - f2));
                      switch (hi % 6) {
                        case 0: r=v; g=t2; b=p2; break;
                        case 1: r=q; g=v; b=p2; break;
                        case 2: r=p2; g=v; b=t2; break;
                        case 3: r=p2; g=q; b=v; break;
                        case 4: r=t2; g=p2; b=v; break;
                        default: r=v; g=p2; b=q; break;
                      }
                      rgb = (((uint32_t)(r*255)) << 16) | (((uint32_t)(g*255)) << 8) | (uint32_t)(b*255);
                    }
                    if (style == 1) {
                      // 波浪：整行连续波动（不再只让已唱的字动，避免唱到时突然开始晃）
                      const float ph = now_s * 3.0f + idxc * 0.75f;
                      gy2 += std::sin(ph) * glyph * 0.14f;
                      gx2 += std::sin(ph * 0.5f) * glyph * 0.02f;
                      glyph2 *= 1.0f + 0.025f * std::sin(ph + 1.2f);
                    } else if (style == 2) {
                      // 呼吸：整行缩放 + 明暗 + 辉光一起呼吸
                      const float br = 0.5f + 0.5f * std::sin(now_s * 1.6f);
                      const float breath = 1.0f + 0.12f * (br - 0.5f) * 2.0f;
                      const float bgx = gx2, bgy = gy2;
                      glyph2 *= breath;
                      gx2 = bgx - (glyph2 - glyph) * chd.w * 0.5f;
                      gy2 = bgy - (glyph2 - glyph) * 0.55f;
                      a_glow1b = (uint32_t)((float)af / 8.0f * (0.35f + 1.3f * br));
                      a_glow2b = (uint32_t)((float)af / 5.0f * (0.35f + 1.1f * br));
                      glow_rgb = 0x00FFE0u;
                    } else if (style == 3) {
                      // 弹跳：新字放大 + 从下方弹起 + 快速回弹
                      if (allow_highlight) {
                        const float cp3 = cpAt(idxc);
                        if (cp3 > 0.0f && cp3 < 1.0f) {
                          const float k3 = 1.0f - cp3;
                          const float e = k3 * k3;
                          glyph2 = glyph * (1.0f + 0.85f * e);
                          gx2 = sx - glyph2 * chd.w * 0.5f;
                          gy2 = sy - glyph2 * 0.55f + glyph * 0.9f * e;
                        }
                      }
                    } else if (style == 4) {
                      // 扫光：柔和的白光带从左到右扫过（宽光带 + 平滑衰减，幅度收敛）
                      if (allow_highlight) {
                        const float sweep = fmodf(now_s * 0.32f, 1.0f);   // 约 3.1 秒扫一遍
                        const float d = std::fabs(((float)idxc + 0.5f) / std::fmax(1.0f, (float)nchars) - sweep);
                        const float band = 0.24f;
                        if (d < band) {
                          const float t = 1.0f - d / band;
                          const float inten = t * t;   // 平滑衰减
                          const int rr = (int)((rgb >> 16) & 0xFF), gg = (int)((rgb >> 8) & 0xFF), bb = (int)(rgb & 0xFF);
                          const int wk = (int)(inten * 150.0f);
                          const int r2 = std::min(255, rr + wk), g2 = std::min(255, gg + wk), b2 = std::min(255, bb + wk);
                          rgb = ((uint32_t)r2 << 16) | ((uint32_t)g2 << 8) | (uint32_t)b2;
                          const float pop = 1.0f + 0.10f * inten;
                          gx2 -= (glyph2 * (pop - 1.0f)) * chd.w * 0.5f;
                          gy2 -= (glyph2 * (pop - 1.0f)) * 0.5f;
                          glyph2 *= pop;
                          a_glow1b = (uint32_t)(af / 3 * (0.35f + inten));
                          a_glow2b = (uint32_t)(af / 3 * (0.25f + 0.8f * inten));
                          glow_rgb = 0xFFFFFFu;
                        }
                      }
                    } else if (style == 5) {
                      // Folia：整行向右上微微扬起 + 由亮到暗的渐变 + 柔和前缘 + 柔光
                      const float along = (nchars > 1) ? (float)idxc / (float)(nchars - 1) : 0.0f;
                      gy2 -= glyph * 0.16f * along;
                      gx2 -= glyph * 0.04f * along;
                      float bright = 1.0f - 0.42f * along;
                      if (allow_highlight) {
                        const float local6 = cpAt(idxc);
                        // 已唱前沿柔和变暗（模拟 uSoftness 前缘）
                        if (local6 >= -0.55f && local6 <= 0.15f) {
                          const float k6 = (local6 + 0.55f) / 0.7f;
                          bright *= 0.92f + 0.08f * k6;
                        }
                        if (local6 > 0.15f) bright *= 0.72f;
                      }
                      const int rb = (int)(((rgb >> 16) & 0xFF) * bright);
                      const int gb = (int)(((rgb >> 8) & 0xFF) * bright);
                      const int bb2 = (int)((rgb & 0xFF) * bright);
                      rgb = ((uint32_t)rb << 16) | ((uint32_t)gb << 8) | (uint32_t)bb2;
                      // 纵向淡出（屏幕上下边缘）
                      {
                        const float vf = std::fmin(1.0f, std::fmin(sy / (s.height * 0.16f),
                                                                  (s.height - sy) / (s.height * 0.16f)));
                        if (vf < 1.0f) glyph2 *= 1.0f;   // 尺寸不变
                        if (vf < 1.0f) { a_glow1b = (uint32_t)(a_glow1b * vf); }
                      }
                      a_glow1b = (uint32_t)((float)af * 0.20f);
                      a_glow2b = (uint32_t)((float)af * 0.12f);
                      glow_rgb = th_glow;
                    }
                    bool flash_hide = false;
                    uint32_t afF = af;
                    if (style == 6) {
                      if (allow_highlight) {
                        const float ageMs = charAge(idxc);
                        if (ageMs < 0.0f) {
                          flash_hide = true;
                        } else {
                          // 文闪：出现瞬间放大到 1.55 倍，160ms 内弹回（绕字中心缩放）
                          const float t = ageMs / 160.0f;
                          const float back = std::fmax(0.0f, 1.0f - t);
                          const float popScale = 1.0f + 0.55f * back * back;
                          gx2 -= (glyph2 * (popScale - 1.0f)) * chd.w * 0.5f;
                          gy2 -= (glyph2 * (popScale - 1.0f)) * 0.5f;
                          glyph2 *= popScale;
                          const float aa = std::fmin(1.0f, t * 3.0f);
                          afF = (uint32_t)((float)af * aa);
                          a_glow1b = (uint32_t)((float)a_glow1b * aa);
                          a_glow2b = (uint32_t)((float)a_glow2b * aa);
                        }
                      }
                    }
                    if (!flash_hide && std::isfinite(gx2) && std::isfinite(gy2) && std::isfinite(glyph2) &&
                        glyph2 > 0.5f && glyph2 < 3000.0f && std::fabs(gx2) < 50000.0f && std::fabs(gy2) < 50000.0f) {
                    cmds.push_back(text(ch, gx2 - glyph2 * 0.05f, gy2 + glyph2 * 0.05f, glyph2,
                                        ((afF / 2) << 24) | 0x000000u));
                    cmds.push_back(text(ch, gx2 + glyph2 * 0.05f, gy2 - glyph2 * 0.05f, glyph2,
                                        ((afF / 3) << 24) | 0x00101010u));
                    cmds.push_back(text(ch, gx2 - glyph2 * 0.06f, gy2 - glyph2 * 0.06f, glyph2 * 1.14f,
                                        (a_glow1b << 24) | glow_rgb));
                    cmds.push_back(text(ch, gx2 - glyph2 * 0.03f, gy2 - glyph2 * 0.03f, glyph2 * 1.06f,
                                        (a_glow2b << 24) | 0x00C8B0u));
                    if (g_glow_strong.load() && !dim) {
                      cmds.push_back(text(ch, gx2 - glyph2 * 0.09f, gy2 - glyph2 * 0.09f, glyph2 * 1.30f,
                                          ((afF / 3) << 24) | glow_rgb));
                      cmds.push_back(text(ch, gx2 - glyph2 * 0.14f, gy2 - glyph2 * 0.14f, glyph2 * 1.48f,
                                          ((afF / 6) << 24) | glow_rgb));
                    }
                    uint32_t af2 = afF;
                    if (style == 5) {
                      const float vf = std::fmin(1.0f, std::fmin(sy / (s.height * 0.18f),
                                                                (s.height - sy) / (s.height * 0.18f)));
                      af2 = (uint32_t)((float)af * std::fmax(0.0f, std::fmin(1.0f, vf)));
                    }
                    cmds.push_back(text(ch, gx2, gy2, glyph2, (af2 << 24) | rgb));
                    if (idxc == 0) { px0 = sx; py0 = sy; }
                    }

                  }
                }
                cursor += chd.w;
                ++idxc;
              }
            }
            {
              std::lock_guard<std::mutex> lk(s_off_mu);
              s_last_t = now_s;
            }
            if (n < 3 || n % 180 == 0)
              flog("render glyph=%.1fpx units=%.1f first=(%.0f,%.0f) alpha=%.2f frac=%.2f rows=%d",
                   (0.40f * slot.scale * (cs.proj[5] * s.height * 0.5f) / 7.0f), units, px0, py0, alpha, frac, rows);
          };

          auto ease_out = [](float t) { float u = 1.0f - t; return 1.0f - u * u * u; };
          static const int kLingerWin[3] = {2200, 3200, 4500};
          static const int kTailFade[3] = {420, 650, 1000};
          static const int kPrevMs[3] = {300, 450, 800};
          const int lingerIdx = g_lyric_linger.load() % 3;
          float a_in = 1.0f;
          const int age = pos - cur.start_ms;
          // 提前出现的这段时间也要可见：淡入按“切句时刻”算，而不是按真实演唱起始
          const int age_vis = age + g_line_lead.load();
          const int lineDur = cur.end_ms - cur.start_ms;
          const float shortK = (lineDur > 0 && lineDur < 1500) ? (float)lineDur / 1500.0f : 1.0f;
          const int fadeInMs = std::max(60, (int)(180.0f * shortK));
          if (age_vis < fadeInMs) a_in = ease_out(std::fmax(0.0f, (float)age_vis / (float)fadeInMs));
          const int tail = cur.end_ms - pos;
          {
            const int tf = kTailFade[lingerIdx];
            const int useTf = (shortK < 1.0f) ? std::max(80, std::min(tf, lineDur / 4)) : tf;
            if (tail < useTf) a_in = std::fmax(0.0f, (float)tail / (float)useTf);
          }
          const float animMs = std::max(200.0f, 520.0f * shortK);
          const float rise_cur = -0.28f * (1.0f - std::fmin(1.0f, (float)age_vis / animMs));
          const float pop = 0.94f + 0.06f * std::fmin(1.0f, (float)age_vis / animMs);
          bool show_cur = cur.active;
          float a_cur = a_in;
          // 没在播放（未开始/已暂停）时不显示歌词，避免进世界就出现上一首的词
          if (!g_audio_started.load() || g_paused.load()) show_cur = false;
          if (g_lyric_random.load()) {
            const int win = kLingerWin[lingerIdx];
            if (age >= win) show_cur = false;
            else if (age > win - 350) a_cur *= (float)(win - age) / 350.0f;
          } else {
            // 间奏/空白段：当前句显示到一定时长后淡出，避免一直"等"
            // 上限要 >= 这句自己的演唱时长，否则慢歌/长句会没唱完就消失
            static const int kMaxShow[3] = {4500, 6500, 9000};
            int ms2 = kMaxShow[lingerIdx];
            {
              int own = (cur.est_ms > 0) ? cur.est_ms : (cur.end_ms - cur.start_ms);
              if (own + 900 > ms2) ms2 = own + 900;
              if (ms2 > 14000) ms2 = 14000;
            }
            if (age > ms2) show_cur = false;
            else if (age > ms2 - 500) a_cur *= (float)(ms2 - age) / 500.0f;
          }
          if (g_lyrics_on.load() && show_cur) render_slot(cur, a_cur, rise_cur, pop, true, false);
          if (g_lyrics_on.load() && g_show_trans.load() && show_cur) {
            std::string tr_text;
            {
              std::lock_guard<std::mutex> lk(g_trans_mu);
              for (auto &it : g_trans_lines) {
                if (it.first == cur.start_ms) { tr_text = it.second; break; }
                const int dd = it.first - cur.start_ms;
                if (dd >= -500 && dd <= 500 && tr_text.empty()) tr_text = it.second;
              }
            }
            if (!tr_text.empty()) {
              LSlot tr = cur;
              tr.text = tr_text;
              {
                static const float kTrOff[3] = {0.52f, 0.78f, 1.10f};
                tr.y = cur.y - kTrOff[g_lyric_spacing.load() % 3];
              }
              tr.scale = cur.scale * 0.72f;
              render_slot(tr, a_cur * 0.85f, rise_cur * 0.6f, 1.0f, false, true);
            }
          }
          draw_flash(cmds, now_ms, s.width, s.height, g_in_world.load(), th_sung, th_glow);
          if (g_lyrics_on.load() && prev.active) {
            const float prevMs = (prev.end_ms - prev.start_ms < 1500) ? 800.0f : 450.0f;
            const float t = (float)(pos - cur.start_ms) / prevMs;
            if (t < 1.0f) render_slot(prev, (1.0f - t) * 0.85f, 0.10f * t, 1.0f, false, true);
          }


        }
      }

      // ---- 驾驶舱歌词（屏幕右侧竖排，当前行放大、逐字点亮、带光晕） ----
      if (g_show_cockpit.load() && (g_audio_started.load() || g_paused.load())) {
        int cpos = smooth_play_pos_ms() + g_lyric_sync_ms.load();
        if (cpos < 0) cpos = 0;
        struct CLine { int off; int ms; std::string text; };
        std::vector<CLine> win;
        std::string trText;
        int curStartMs = 0, curNextMs = 0;
        bool haveCur = false;
        {
          std::lock_guard<std::mutex> lk(g_lrc_mu);
          const size_t n = g_lrc.size();
          if (n > 0) {
            const size_t idx = lrc_index_nolock(cpos + g_line_lead.load());
            if (idx != (size_t)-1) {
              curStartMs = g_lrc[idx].ms;
              curNextMs = (idx + 1 < n) ? g_lrc[idx + 1].ms : 0;
              haveCur = true;
              for (int k = -2; k <= 3; ++k) {
                const int j = (int)idx + k;
                if (j < 0 || j >= (int)n) continue;
                CLine cl; cl.off = k; cl.ms = g_lrc[(size_t)j].ms; cl.text = g_lrc[(size_t)j].text;
                if (!cl.text.empty()) win.push_back(cl);
              }
            }
          }
        }
        int curEstMs = 1000, curEndMs = 0;
        if (haveCur) {
          int chars_n = 0;
          for (auto &cl : win) if (cl.off == 0) {
            for (unsigned char ch : cl.text) if ((ch & 0xC0) != 0x80) ++chars_n;
            break;
          }
          curEstMs = chars_n * g_pace_ms.load() + 250;
          if (curEstMs < 1000) curEstMs = 1000;
          if (curEstMs > 15000) curEstMs = 15000;
          {
            const int sp = yrc_line_span_for(curStartMs);
            if (sp > 0 && sp + 500 > curEstMs) curEstMs = std::min(sp + 500, 15000);
          }
          const int nextStart = curNextMs > 0 ? curNextMs : curStartMs + curEstMs;
          curEndMs = (nextStart - curStartMs > curEstMs * 2) ? curStartMs + curEstMs : nextStart;
        }
        if (haveCur && !win.empty()) {
          const bool inGap = cpos > curEndMs;   // 间奏/空白：不隐藏，只是不高亮
          if (g_show_trans.load()) {
            std::lock_guard<std::mutex> tl(g_trans_mu);
            for (auto &it : g_trans_lines) {
              if (it.first == curStartMs) { trText = it.second; break; }
              const int dd = it.first - curStartMs;
              if (dd >= -500 && dd <= 500 && trText.empty()) trText = it.second;
            }
          }
          // 主题色
          uint32_t cSung = 0x6FE7FFu, cGlow = 0x00FFD0u, cUng = 0xF2F2F2u;
          const bool cRainbow = g_lyric_theme.load() == 5;
          switch (g_lyric_theme.load()) {
            case 1: cSung = 0xFF9BD2u; cGlow = 0xFF6EC7u; cUng = 0xF7EAF5u; break;
            case 2: cSung = 0xFFC46Bu; cGlow = 0xFF9E3Du; cUng = 0xFFF6E6u; break;
            case 3: cSung = 0x7BFFC4u; cGlow = 0x2FE08Fu; cUng = 0xF0FFF8u; break;
            case 4: cSung = 0xFFFFFFu; cGlow = 0xAAAAAAu; cUng = 0xF2F2F2u; break;
            default: break;
          }
          float cfrac = 0.0f;
          {
            int span = (curEndMs > curStartMs) ? (curEndMs - curStartMs) : curEstMs;
            if (curEstMs > 0 && curEstMs < span) span = curEstMs;
            if (span < 1) span = 1;
            cfrac = std::fmax(0.0f, std::fmin(1.0f, (float)(cpos - curStartMs) / (float)span));
          }
          // 逐字时间（与 3D 歌词相同的数据源）：句内相对时间
          int cyrcOff = -1, cyrcCnt = 0, cyrcLineStart = 0;
          if (g_yrc_ready.load() == 1) {
            int bestDiff = 1000000;
            for (int li = 0; li < g_yrc_lineCnt; ++li) {
              const int dd2 = std::abs(g_yrc_li[li].lineStart - curStartMs);
              if (dd2 < bestDiff) { bestDiff = dd2; cyrcOff = g_yrc_li[li].off; cyrcCnt = g_yrc_li[li].cnt; cyrcLineStart = g_yrc_li[li].lineStart; }
            }
            if (bestDiff > 2500) { cyrcOff = -1; cyrcCnt = 0; }
          }
          const float cscale = std::fmax(0.3f, (float)g_cockpit_scale.load() / 100.0f);
          const float curSize = 42.0f * cscale;
          const float othSize = 27.0f * cscale;
          const float rowH = curSize * 1.5f;
          const bool cLeft = g_cockpit_left.load();
          const float cEdge = cLeft ? (s.width * 0.005f) : (s.width - s.width * 0.005f);
          const float rightEdge = cEdge;   // 兼容下面引用
          const float maxW = s.width * 0.44f;
          const float centerY = s.height * 0.46f;
          const float cNowSec = (float)((std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now().time_since_epoch()).count() % 1000000) / 1000.0);
          // 换句平滑上滚：新句从下方滑上来，旧句滑上去，约 0.32s
          static long long scroll_key = -1;
          static long long scroll_t0 = 0;
          const long long cnow_ms = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now().time_since_epoch()).count();
          if (scroll_key != (long long)curStartMs) {
            if (scroll_key != -1) scroll_t0 = cnow_ms;
            scroll_key = (long long)curStartMs;
          }
          float scrollT = 1.0f;
          if (scroll_t0 > 0) scrollT = std::fmin(1.0f, (float)(cnow_ms - scroll_t0) / 320.0f);
          const float ease = scrollT * scrollT * (3.0f - 2.0f * scrollT);
          const float scroll = 1.0f - ease;
          struct CCh { const char *p; int len; float w; };
          for (auto &cl : win) {
            const bool isCur = (cl.off == 0);
            const float size = isCur ? (othSize + (curSize - othSize) * (1.0f - scroll)) : othSize;
            const float alpha = isCur ? (0.45f + 0.55f * (1.0f - scroll)) : (std::abs(cl.off) == 1 ? 0.50f : 0.26f);
            float y = centerY + ((float)cl.off + scroll) * rowH - size * 0.5f;
            if (!isCur) y -= 0.0f;
            std::vector<CCh> chs;
            float total = 0.0f;
            for (const char *p = cl.text.c_str(); *p;) {
              unsigned char c = (unsigned char)*p;
              int len = 1; float w = lyric_char_w(p);
              if (c >= 0xF0) len = 4;
              else if (c >= 0xE0) len = 3;
              else if (c >= 0xC0) len = 2;
              chs.push_back({p, len, w});
              total += w; p += len;
            }
            if (total <= 0.0f) continue;
            float px = cLeft ? cEdge : (cEdge - total * size);
            if (cLeft) {
              if (px + total * size > maxW) px = maxW - total * size;   // 防止过长溢出到屏幕右半
            } else {
              if (px < s.width - maxW) px = s.width - maxW;   // 防止过长溢出到屏幕左半
            }
            const int nch = (int)chs.size();
            auto cCharK = [&](int cidx) -> float {
              if (cyrcOff >= 0 && cidx >= 0 && cidx < cyrcCnt && cyrcOff + cidx < kMaxYrcChars) {
                const float relPos = (float)(cpos - curStartMs) + 30.0f;
                const float stRel = (float)(g_yrc_cs[cyrcOff + cidx] - cyrcLineStart);
                const float du2 = std::fmax(1.0f, (float)g_yrc_cd[cyrcOff + cidx]);
                if (relPos + 400.0f < stRel) return 0.0f;
                return std::fmax(0.0f, std::fmin(1.0f, (relPos - stRel) / du2));
              }
              return std::fmax(0.0f, std::fmin(1.0f, cfrac * (float)nch - (float)cidx));
            };
            int i = 0;
            for (auto &cc : chs) {
              std::string_view ch(cc.p, (size_t)cc.len);
              uint32_t col = cUng;
              if (isCur && !inGap) {
                const float k = cCharK(i);
                if (cRainbow) {
                  const float hue = fmodf(cNowSec * 0.28f + (float)i * 0.045f, 1.0f);
                  const float h6 = hue * 6.0f;
                  const int hi = (int)h6;
                  const float f2 = h6 - (float)hi;
                  const float v = 0.95f, s2 = 0.85f;
                  float r = 0, g = 0, b = 0;
                  const float p2 = v * (1 - s2), q = v * (1 - s2 * f2), t2 = v * (1 - s2 * (1 - f2));
                  switch (hi % 6) {
                    case 0: r=v; g=t2; b=p2; break;
                    case 1: r=q; g=v; b=p2; break;
                    case 2: r=p2; g=v; b=t2; break;
                    case 3: r=p2; g=q; b=v; break;
                    case 4: r=t2; g=p2; b=v; break;
                    default: r=v; g=p2; b=q; break;
                  }
                  col = (((uint32_t)(r * 255)) << 16) | (((uint32_t)(g * 255)) << 8) | (uint32_t)(b * 255);
                } else {
                  const int r0 = (cUng >> 16) & 0xFF, g0 = (cUng >> 8) & 0xFF, b0 = cUng & 0xFF;
                  const int r1 = (cSung >> 16) & 0xFF, g1 = (cSung >> 8) & 0xFF, b1 = cSung & 0xFF;
                  col = ((uint32_t)(r0 + (r1 - r0) * k) << 16) | ((uint32_t)(g0 + (g1 - g0) * k) << 8) |
                        (uint32_t)(b0 + (b1 - b0) * k);
                }
              }
              const uint8_t a8 = (uint8_t)(std::fmax(0.0f, std::fmin(1.0f, alpha)) * 255.0f + 0.5f);
              // 阴影（增强可读性）
              cmds.push_back(text(ch, px + 1.5f, y + 1.5f, size, ((uint32_t)(a8 / 2) << 24) | 0x000000u));
              if (isCur && !inGap && g_glow_strong.load()) {
                cmds.push_back(text(ch, px - size * 0.04f, y - size * 0.04f, size * 1.12f,
                                    ((uint32_t)(a8 / 4) << 24) | (cGlow & 0xFFFFFFu)));
              }
              cmds.push_back(text(ch, px, y, size, ((uint32_t)a8 << 24) | (col & 0xFFFFFFu)));
              px += cc.w * size;
              ++i;
            }
            if (isCur && !trText.empty()) {
              // 翻译副行：右对齐放在当前行正下方；太长就直接不显示
              const float trSize = 22.0f * cscale;
              const float tmaxW = s.width * 0.44f;
              struct TCh { const char *p; int len; float w; };
              std::vector<TCh> tchs;
              float tw = 0.0f;
              bool tooLong = false;
              for (const char *p = trText.c_str(); *p;) {
                unsigned char c = (unsigned char)*p;
                int len = 1; float w = lyric_char_w(p);
                if (c >= 0xF0) len = 4;
                else if (c >= 0xE0) len = 3;
                else if (c >= 0xC0) len = 2;
                tchs.push_back({p, len, w});
                tw += w;
                if (tw * trSize > tmaxW) { tooLong = true; break; }
                p += len;
              }
              if (!tooLong) {
                float tpx = cLeft ? cEdge : (cEdge - tw * trSize);
                const float ty = centerY + scroll * rowH + size * 0.5f + 4.0f;
                for (auto &tc : tchs) {
                  std::string_view ch(tc.p, (size_t)tc.len);
                  const uint8_t ta = 0xCC;
                  cmds.push_back(text(ch, tpx + 1.2f, ty + 1.2f, trSize, ((uint32_t)(ta / 2) << 24) | 0x000000u));
                  cmds.push_back(text(ch, tpx, ty, trSize, ((uint32_t)ta << 24) | 0x00BFE9DFu));
                  tpx += tc.w * trSize;
                }
              }
            }
          }
        }
      }
      pl::modmenu::submitDrawCommands(g_module_id, std::span<const pl::modmenu::DrawCommand>(cmds));
    }
    ++n;
    next_frame += std::chrono::milliseconds(16);
    {
      const auto now_tp = std::chrono::steady_clock::now();
      if (next_frame > now_tp) std::this_thread::sleep_until(next_frame);
      else if (now_tp - next_frame > std::chrono::milliseconds(200)) next_frame = now_tp;
    }
  }
}

bool try_register(const char *module_id, const char *mod_id) {
  pl::modmenu::ModuleInfo mi{};
  std::memset(mi.raw, 0, sizeof(mi.raw));
  putString(mi.raw + 0, module_id);
  putString(mi.raw + 24, "Dango Probe");
  putString(mi.raw + 48, "camera probe");
  putString(mi.raw + 72, mod_id);
  mi.raw[96] = 1;
  bool ok = pl::modmenu::registerModule(mi);
  flog("registerModule(%s, %s) -> %d", module_id, mod_id, (int)ok);
  return ok;
}

void try_register_all() {
  // moduleId 与模组名保持一致，避免启动器把按钮/模块状态关联错
  if (try_register("DangoMusic2", "DangoMusic2")) { g_module_id = "DangoMusic2"; return; }
  if (try_register("DangoProbe", "DangoProbe")) { g_module_id = "DangoProbe"; return; }
  if (try_register("dangoprobe", "DangoProbe")) { g_module_id = "dangoprobe"; return; }
}

struct ModContext;

extern "C" {

struct Regist {
  void *instance;
  bool (*load)(JNIEnv *, ModContext &);
  bool (*enable)(JNIEnv *, ModContext &);
  bool (*disable)(JNIEnv *, ModContext &);
  bool (*unload)(JNIEnv *, ModContext &);
};

void try_register_all();
void register_ball_button();
static bool on_load(JNIEnv *, ModContext &) {
  // 用 dladdr 从自身加载路径推断实例名：
  //   /data/data/.../cache/native_mods/<实例>/mods/<模组>/libdangoprobe.so
  {
    Dl_info info{};
    if (dladdr((void *)&on_load, &info) && info.dli_fname) {
      const std::string p = info.dli_fname;
      const std::string key = "native_mods/";
      auto k = p.find(key);
      if (k != std::string::npos) {
        auto rest = p.substr(k + key.size());
        auto slash = rest.find('/');
        if (slash != std::string::npos) {
          const std::string instance = rest.substr(0, slash);
          if (!instance.empty() && instance.find("..") == std::string::npos) {
            const std::string dir = "/sdcard/Android/media/org.levimc.launcher/minecraft/" + instance +
                                    "/mods/DangoProbe/data";
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            FILE *f = fopen((dir + "/probe.log").c_str(), "a");
            if (f) {
              fclose(f);
              g_data_dir = dir;
              g_log_path = dir + "/probe.log";
              g_explicit_data = true;
              LOGI("DangoProbe data dir -> %s", dir.c_str());
            }
          }
        }
      }
    }
  }
  if (!g_explicit_data) setup_paths();
  flog("data dir: %s", g_data_dir.c_str());
  LOGI("DangoProbe data dir = %s", g_data_dir.c_str());
  flog("=== DangoProbe v%s load ===", kDangoVer);
  // 尽早注册模块与悬浮球按钮：让启动器在 overlay 初始化扫描时就能看到
  try_register_all();
  if (!g_module_id.empty()) {
    pl::modmenu::unregisterButton("dango.ball");   // 去掉启动器方形按钮，只保留原生悬浮球
    g_early_registered.store(true);
    flog("early register done: module=%s", g_module_id.c_str());
    // 主动触发启用事件，让启动器补挂外部按钮
    pl::modmenu::setModuleEnabled(g_module_id, true);
    flog("setModuleEnabled(%s, true) called", g_module_id.c_str());
  }
  return true;
}

static bool on_enable(JNIEnv *env, ModContext &ctx) {
  query_display_size(env);
  g_ball_x.store(-1.0f);
  g_ball_y.store(-1.0f);
  dl_iterate_phdr(lib_phdr_cb, nullptr);
  flog("enable: lib base=0x%llx", (unsigned long long)g_lib_base.load());
  try_register_all();

  install_preloader_touch_hook();
  install_activity_hook();
  install_doc_hook();
  if (!g_early_registered.load()) try_register_all();
  flog("enable: build_id=%s", g_build_id[0] ? g_build_id : "(none)");
  g_addrs = pick_addrs(g_build_id);
  if (g_addrs.ctor == 0) {
    g_auto_cam.store(1);
    flog("enable: unknown build -> runtime camera scan mode");
  }
  flog("version addrs: ctor=0x%llx res=0x%llx push=0x%llx vt=0x%llx",
       (unsigned long long)g_addrs.ctor, (unsigned long long)g_addrs.res,
       (unsigned long long)g_addrs.push, (unsigned long long)g_addrs.vt_listener);
  if (!g_addrs.ctor || !g_addrs.res || !g_addrs.push) {
    flog("hook skipped: unknown build_id %s", g_build_id);
  } else if (g_lib_base.load()) {
    void *target = (void *)(g_lib_base.load() + g_addrs.ctor);
    int rc = pl::memory::hook(target, (void *)&ctor_detour, (void **)&g_ctor_orig,
                              pl::memory::Normal);
    flog("hook ctor @0x%llx -> rc=%d orig=%p", (unsigned long long)(uintptr_t)target, rc,
         (void *)g_ctor_orig);
  }

  g_vm = *(JavaVM **)&ctx;
  load_lrc();
  sync_load();
  title_cache_load();
  {
    const char *cands[] = {"font.ttf", "font.otf"};
    for (const char *name : cands) {
      std::string p = g_data_dir + "/" + name;
      if (FILE *f = fopen(p.c_str(), "rb")) {
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (n > 1000 && n < 30 * 1024 * 1024) {
          std::vector<unsigned char> buf((size_t)n);
          fread(buf.data(), 1, buf.size(), f);
          const bool ok = pl::modmenu::registerFont(
              "dango", std::span<const unsigned char>(buf.data(), buf.size()));
          flog("font: %s %ld bytes -> %d", name, n, (int)ok);
          if (ok) g_font_id = "dango";
        }
        fclose(f);
        break;
      }
    }
    if (g_font_id.empty()) flog("font: using default (put font.ttf in data dir to override)");
  }

  // 注意：不再 hook OreUI 的资源处理器/路由（会和 LHolo 等其它模组抢接口冲突）。
  // 我们已改用原生 WindowManager 菜单，不需要 OreUI 注入。
  flog("oreui: hooks disabled (native menu only)");
  if (g_lib_base.load() && g_addrs.touch) {
    const uintptr_t lb = g_lib_base.load();
    const int rc5 = pl::memory::hook((void *)(lb + g_addrs.touch), (void *)&on_touch_jni,
                                     (void **)&g_touch_orig, pl::memory::Normal);
    flog("touch: hook onTouchEventNative rc=%d orig=%p", rc5, (void *)g_touch_orig);
  }

  if (!g_module_id.empty()) {
    auto make_button = [&](const char *id, const char *label, void (*cb)(std::string_view, int, float)) {
      pl::modmenu::ButtonInfo bi{};
      std::memset(&bi, 0, sizeof(bi));
      putString(bi.buttonId, id);
      putString(bi.moduleId, g_module_id);
      putString(bi.displayName, label);
      putString(bi.modId, "DangoProbe");
      putString(bi.label, label);
      bi.behavior = 0;
      bi.defaultVisible = 1;
      bi.stylePreset = 0;
      bi.normalBgColor = 0xCC2A2A2A;
      bi.activeBgColor = 0xCC3A9E7F;
      bi.textColor = 0xFFFFFFFF;
      bi.activeTextColor = 0xFFFFFFFF;
      bi.widthScale = 1.0f;
      bi.heightScale = 1.0f;
      bi.iconFormat = 0;
      bi.hideLabelWhenIconPresent = 0;
      bi.onEvent = cb;
      const bool ok = pl::modmenu::registerButton(bi);
      flog("registerButton(%s) -> %d", id, (int)ok);
    };
    (void)make_button;  // 旧按钮方案停用（改用原生悬浮球）
  }

  if (g_running.exchange(true)) return true;
  g_draw_thread = std::thread(draw_loop);
  std::thread(audio_thread).detach();
  login_load_cookie();
  {
    FILE *bf = fopen((g_data_dir + "/ball_hidden.flag").c_str(), "rb");
    if (bf) { fclose(bf); g_ball_visible.store(false); flog("ball: hidden (persisted)"); }
  }
  std::thread([] {
    // 等 router（游戏启动 push '/main-menu/...' 即捕获）
    for (int i = 0; i < 240 && g_running.load(); ++i) {
      if (g_router_for_push) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    if (!g_router_for_push || !g_lib_base.load()) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    const uintptr_t router = (uintptr_t)g_router_for_push & 0x00FFFFFFFFFFFFFFULL;
    auto mapped = [](uintptr_t p) {
      MapRange r = find_range(p & 0x00FFFFFFFFFFFFFFULL);
      return r.start != 0;
    };
    auto read_ptr = [&](uintptr_t p) { return *(uintptr_t *)(p & 0x00FFFFFFFFFFFFFFULL) & 0x00FFFFFFFFFFFFFFULL; };
    const uintptr_t matcher = read_ptr(router + 0x70);
    if (!mapped(matcher)) { flog("hijack: matcher unmapped"); return; }
    const uintptr_t begin = read_ptr(matcher + 0x08);
    const uintptr_t end = read_ptr(matcher + 0x10);
    const long span = (long)(end - begin);
    flog("hijack: matcher=0x%llx begin=0x%llx span=%ld", (unsigned long long)matcher,
         (unsigned long long)begin, span);
    if (!span || span > (1 << 20) || !mapped(begin)) return;
    const int stride = 160;
    const int count = (int)(span / stride);
    // 扫描每条 entry 内 8 字节对齐处的 std::string 头，找目标路由
    static const char *kCandidates[] = {
        "/oreui-settings/gamma", "/oreui-settings/general", "/inbox-settings",
        "/player-report", "/join-realms-server", "/msa-profile", "/screenshot-gallery"};
    std::string target;
    uintptr_t found_hdr = 0;
    for (size_t ci = 0; ci < sizeof(kCandidates) / sizeof(kCandidates[0]) && !found_hdr; ++ci) {
      target = kCandidates[ci];
    for (int i = 0; i < count && !found_hdr; ++i) {
      const uintptr_t entry = begin + (uintptr_t)i * stride;
      for (int off = 0; off + 24 <= stride; off += 8) {
        const uintptr_t hdr = entry + off;
        if (!mapped(hdr)) continue;
        const unsigned char *b = (const unsigned char *)hdr;
        if (b[0] & 1) {  // 长串
          const size_t n = *(const size_t *)(hdr + 8);
          const uintptr_t data = read_ptr(hdr + 16);
          if (n == target.size() && mapped(data)) {
            if (std::memcmp((const void *)data, target.data(), n) == 0) { found_hdr = hdr; break; }
          }
        } else {
          const size_t n = b[0] >> 1;
          if (n == target.size() && std::memcmp(b + 1, target.data(), n) == 0) { found_hdr = hdr; break; }
        }
      }
    }
    }
    if (!found_hdr) { flog("hijack: route string not found"); return; }
    flog("hijack: found route string @0x%llx", (unsigned long long)found_hdr);
    // 原地改名成短串 "/dango/menu"
    static std::string ours = "/dango/menu";
    unsigned char *p = (unsigned char *)found_hdr;
    std::memset(p, 0, 24);
    p[0] = (unsigned char)(ours.size() << 1);
    std::memcpy(p + 1, ours.data(), ours.size());
    g_route_ready.store(true);
    flog("hijack: route renamed to '%s'", ours.c_str());
  }).detach();
  return true;
}

static bool on_disable(JNIEnv *, ModContext &) {
  flog("disable");
  g_running = false;
  if (g_draw_thread.joinable()) g_draw_thread.join();
  return true;
}

static bool on_unload(JNIEnv *, ModContext &) {
  g_running = false;
  if (g_draw_thread.joinable()) g_draw_thread.join();
  return true;
}

static Regist g_reg{nullptr, on_load, on_enable, on_disable, on_unload};
__attribute__((visibility("default"))) Regist *PLGetModRegistration() { return &g_reg; }

}  // extern "C"
}  // namespace
