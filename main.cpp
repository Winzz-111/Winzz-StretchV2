// Winzz Stretch - modul Zygisk.
// Cara kerja: untuk game target, ukuran buffer render (window surface) dibuat lebih kecil
// (mis. 1920x1080 di layar 2400x1080). SurfaceFlinger lalu meregangkan buffer itu memenuhi layar
// => gambar gepeng penuh layar tanpa bar hitam dan tanpa mengubah ukuran layar sistem.
#include <android/log.h>
#include <android/native_window.h>
#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <cstdio>
#include <cctype>
#include <link.h>
#include <sys/mman.h>
#include <unistd.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cctype>
#include <cstring>
#include <set>
#include <string>
#include <thread>
#include "zygisk.hpp"

#define TAG "WinzzStretch"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)

#ifndef R_AARCH64_GLOB_DAT
#define R_AARCH64_GLOB_DAT 1025
#endif
#ifndef R_AARCH64_JUMP_SLOT
#define R_AARCH64_JUMP_SLOT 1026
#endif

static int g_a = 0, g_b = 0;           // rasio target a:b (a >= b)
static int g_fullLo = 0, g_fullHi = 0; // ukuran asli layar (sisi pendek / panjang)

// ---- hitung ukuran buffer baru ----
static bool calc(ANativeWindow *w, int &W, int &H) {
    if (!w || g_a <= 0 || g_b <= 0) return false;
    int cw = ANativeWindow_getWidth(w), ch = ANativeWindow_getHeight(w);
    if (cw <= 0 || ch <= 0) return false;
    if (!g_fullLo) { g_fullLo = std::min(cw, ch); g_fullHi = std::max(cw, ch); }
    int nh = g_fullLo * g_a / g_b;
    nh &= ~1;
    if (nh >= g_fullHi || nh < 64) return false;
    bool land = cw >= ch;
    W = land ? nh : g_fullLo;
    H = land ? g_fullLo : nh;
    return true;
}

static void apply(ANativeWindow *w) {
    int W, H;
    if (calc(w, W, H)) {
        ANativeWindow_setBuffersGeometry(w, W, H, 0);
        LOGI("stretch %dx%d (rasio %d:%d)", W, H, g_a, g_b);
    }
}

// ---- hook ----
typedef void *(*egl_cws_t)(void *, void *, ANativeWindow *, const int *);
static egl_cws_t o_egl = nullptr;
static void *h_egl(void *d, void *c, ANativeWindow *w, const int *a) {
    apply(w);
    return o_egl(d, c, w, a);
}

struct VkASCI { uint32_t sType; const void *pNext; uint32_t flags; ANativeWindow *window; };
typedef int (*vk_cs_t)(void *, const void *, const void *, void *);
static vk_cs_t o_vk = nullptr;
static int h_vk(void *i, const void *ci, const void *al, void *s) {
    if (ci) apply(((const VkASCI *)ci)->window);
    return o_vk(i, ci, al, s);
}

typedef int32_t (*sbg_t)(ANativeWindow *, int32_t, int32_t, int32_t);
static sbg_t o_sbg = nullptr;
static int32_t h_sbg(ANativeWindow *w, int32_t ww, int32_t hh, int32_t f) {
    int W, H;
    if (ww == 0 && hh == 0 && calc(w, W, H)) return o_sbg(w, W, H, f);
    return o_sbg(w, ww, hh, f);
}

// ---- GOT patching (tanpa library tambahan) ----
static int original_protection(uintptr_t address) {
    FILE *maps = fopen("/proc/self/maps", "r");
    if (!maps) return PROT_READ;
    char line[512], perms[5] = "r--";
    unsigned long start = 0, end = 0;
    while (fgets(line, sizeof(line), maps)) {
        if (sscanf(line, "%lx-%lx %4s", &start, &end, perms) == 3 &&
            address >= start && address < end) break;
    }
    fclose(maps);
    int prot = 0;
    if (perms[0] == 'r') prot |= PROT_READ;
    if (perms[1] == 'w') prot |= PROT_WRITE;
    if (perms[2] == 'x') prot |= PROT_EXEC;
    return prot ? prot : PROT_READ;
}

static void patch_slot(void **slot, void *fn) {
    if (!slot || *slot == fn) return;
    const uintptr_t ps = (uintptr_t)sysconf(_SC_PAGESIZE);
    if (!ps) return;
    const uintptr_t pg = (uintptr_t)slot & ~(ps - 1);
    const int old_prot = original_protection((uintptr_t)slot);
    if (mprotect((void *)pg, ps, old_prot | PROT_WRITE) != 0) return;
    *slot = fn;
    __builtin___clear_cache((char *)slot, (char *)slot + sizeof(void *));
    mprotect((void *)pg, ps, old_prot);
}

static void patch_relocs(uintptr_t base, const ElfW(Rela) *r, size_t bytes, const ElfW(Sym) *symtab,
                         const char *strtab) {
    size_t n = bytes / sizeof(ElfW(Rela));
    for (size_t k = 0; k < n; k++) {
        uint32_t type = ELF64_R_TYPE(r[k].r_info);
        if (type != R_AARCH64_GLOB_DAT && type != R_AARCH64_JUMP_SLOT) continue;
        const char *nm = strtab + symtab[ELF64_R_SYM(r[k].r_info)].st_name;
        void **slot = (void **)(base + r[k].r_offset);
        if (!strcmp(nm, "eglCreateWindowSurface") && o_egl) patch_slot(slot, (void *)h_egl);
        else if (!strcmp(nm, "vkCreateAndroidSurfaceKHR") && o_vk) patch_slot(slot, (void *)h_vk);
        else if (!strcmp(nm, "ANativeWindow_setBuffersGeometry") && o_sbg) patch_slot(slot, (void *)h_sbg);
    }
}

static void patch_lib(const dl_phdr_info *info) {
    uintptr_t base = info->dlpi_addr;
    const ElfW(Dyn) *dyn = nullptr;
    for (int i = 0; i < info->dlpi_phnum; i++)
        if (info->dlpi_phdr[i].p_type == PT_DYNAMIC) dyn = (const ElfW(Dyn) *)(base + info->dlpi_phdr[i].p_vaddr);
    if (!dyn) return;
    auto fix = [&](uintptr_t v) -> uintptr_t { return v < base ? base + v : v; };
    const ElfW(Sym) *symtab = nullptr; const char *strtab = nullptr;
    const ElfW(Rela) *jmprel = nullptr, *rela = nullptr; size_t pltsz = 0, relasz = 0;
    for (; dyn->d_tag != DT_NULL; dyn++) {
        switch (dyn->d_tag) {
            case DT_SYMTAB: symtab = (const ElfW(Sym) *)fix(dyn->d_un.d_ptr); break;
            case DT_STRTAB: strtab = (const char *)fix(dyn->d_un.d_ptr); break;
            case DT_JMPREL: jmprel = (const ElfW(Rela) *)fix(dyn->d_un.d_ptr); break;
            case DT_PLTRELSZ: pltsz = dyn->d_un.d_val; break;
            case DT_RELA: rela = (const ElfW(Rela) *)fix(dyn->d_un.d_ptr); break;
            case DT_RELASZ: relasz = dyn->d_un.d_val; break;
        }
    }
    if (!symtab || !strtab) return;
    if (jmprel && pltsz) patch_relocs(base, jmprel, pltsz, symtab, strtab);
    if (rela && relasz) patch_relocs(base, rela, relasz, symtab, strtab);
}

static std::set<uintptr_t> g_done;
static bool g_allResolved = false;

static int iter_cb(dl_phdr_info *info, size_t, void *) {
    const char *nm = info->dlpi_name;
    if (!nm || !strstr(nm, "/data/") || strstr(nm, "/data/adb") || strstr(nm, "winzz")) return 0;
    if (g_done.count(info->dlpi_addr)) return 0;
    patch_lib(info);
    if (g_allResolved) g_done.insert(info->dlpi_addr);
    return 0;
}

static void worker() {
    // Scan berkala selama 60 detik untuk library game yang dimuat terlambat.
    for (int i = 0; i < 240; i++) {
        if (!o_egl) o_egl = (egl_cws_t)dlsym(RTLD_DEFAULT, "eglCreateWindowSurface");
        if (!o_sbg) o_sbg = (sbg_t)dlsym(RTLD_DEFAULT, "ANativeWindow_setBuffersGeometry");
        if (!o_vk) o_vk = (vk_cs_t)dlsym(RTLD_DEFAULT, "vkCreateAndroidSurfaceKHR");
        g_allResolved = o_egl && o_sbg && o_vk;
        if (o_egl || o_sbg || o_vk) dl_iterate_phdr(iter_cb, nullptr);
        usleep(250000);
    }
}

// ---- modul Zygisk ----
class WinzzModule : public zygisk::ModuleBase {
public:
    void onLoad(zygisk::Api *api, JNIEnv *env) override { api_ = api; env_ = env; }

    void preAppSpecialize(zygisk::AppSpecializeArgs *args) override {
        std::string pkg;
        if (args->nice_name) {
            const char *n = env_->GetStringUTFChars(args->nice_name, nullptr);
            if (n) { pkg = n; env_->ReleaseStringUTFChars(args->nice_name, n); }
        }
        // Game secondary processes remain supported, but never inject into WebView/
        // sandboxed/isolated renderer processes even when they share the package prefix.
        const std::string lower = [&]() { std::string x = pkg; std::transform(x.begin(), x.end(), x.begin(), ::tolower); return x; }();
        if (lower.find("sandboxed_process") != std::string::npos ||
            lower.find("webview") != std::string::npos ||
            lower.find("isolated") != std::string::npos) {
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }
        auto c = pkg.find(':');
        if (c != std::string::npos) pkg = pkg.substr(0, c);
        if (!pkg.empty()) load_config(pkg);
        if (!on_) api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
    }

    void postAppSpecialize(const zygisk::AppSpecializeArgs *) override {
        if (on_) std::thread(worker).detach();
    }

private:
    zygisk::Api *api_ = nullptr;
    JNIEnv *env_ = nullptr;
    bool on_ = false;

    void load_config(const std::string &pkg) {
        int dir = api_->getModuleDir();
        int fd = openat(dir, "targets.conf", O_RDONLY);
        if (fd < 0) return;
        char buf[8192];
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n <= 0) return;
        buf[n] = 0;
        for (char *line = strtok(buf, "\n"); line; line = strtok(nullptr, "\n")) {
            char p[256], r[32];
            if (sscanf(line, "%255s %31s", p, r) != 2) continue;
            if (pkg != p) continue;
            int a = 0, b = 0;
            if (sscanf(r, "%d:%d", &a, &b) == 2 && a >= b && b > 0) { g_a = a; g_b = b; on_ = true; }
        }
    }
};

REGISTER_ZYGISK_MODULE(WinzzModule)
