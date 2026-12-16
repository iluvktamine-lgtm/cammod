// cammod (tanpa Dobby): geser kamera otomatis mengikuti kemiringan motor (Rmoto Online)
// Alamat/offset diambil dari dump.cs milik build ini:
//   GameManager.ChaseCamera         RVA 0x2926330
//   GameManager.ChaseCameraNoWob    RVA 0x2933A48
//   GameManager.rider (RiderRig)    offset 0x48
//   RiderRig.lean                   offset 0x110
//   CamCfg.side (static float)      dibaca via API il2cpp (tanpa alamat tetap)
#include <android/log.h>
#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <stdarg.h>
#include <string.h>

#define TAG "cammod"
static int g_lines = 0;
static void Log(const char* fmt, ...) {
    char buf[320]; va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    __android_log_print(ANDROID_LOG_INFO, TAG, "%s", buf);
    if (g_lines++ > 400) return;            // batasi ukuran file log
    mkdir("/sdcard/Android/media/com.Rmoto.online", 0777);
    mkdir("/sdcard/Android/data/com.Rmoto.online/files", 0777);
    static const char* paths[] = {"/sdcard/Android/media/com.Rmoto.online/cammod_log.txt",
                                  "/sdcard/Download/cammod_log.txt",
                                  "/sdcard/Android/data/com.Rmoto.online/files/cammod_log.txt"};
    for (const char* p : paths) { FILE* f = fopen(p, "a"); if (f) { fprintf(f, "%s\n", buf); fclose(f); } }
}
#define LOGI(...) Log(__VA_ARGS__)

static const uintptr_t RVA_CHASE    = 0x2926330;
static const uintptr_t RVA_CHASE_NW = 0x2933A48;
static const int OFF_RIDER = 0x48;    // GameManager.rider
static const int OFF_LEAN  = 0x110;   // RiderRig.lean
static const int OFF_LEANV = 0x8A4;   // GameManager.leanV

// ---- pengaturan (bisa diubah lewat file teks, lihat LoadCfg) ----
static struct {
    int   enable  = 1;
    float gain    = 0.5f;   // batas geser: -gain .. +gain
    float tau     = 0.15f;  // detik, makin besar makin halus/lambat
    float sign    = 1.0f;   // ganti ke -1 kalau arah geser terbalik
    float leanRef = 0.0f;   // 0 = kalibrasi otomatis dari puncak lean
    int   log     = 1;      // 1 = tulis nilai lean ke log (untuk kalibrasi)
    int   probe   = 1;      // 1 = TES: geser kamera tetap +0.4 (tanpa lean) supaya terlihat jelas. Set 0 setelah terbukti jalan
    int   src     = 0;      // sumber lean: 0 = RiderRig.lean, 1 = GameManager.leanV
} C;

static void LoadCfg() {
    FILE* f = fopen("/sdcard/Android/media/com.Rmoto.online/cammod.txt", "r");
    if (!f) f = fopen("/sdcard/Download/cammod.txt", "r");
    if (!f) f = fopen("/sdcard/Android/data/com.Rmoto.online/files/cammod.txt", "r");
    if (!f) return;
    char k[64]; float v;
    while (fscanf(f, " %63[^=]=%f", k, &v) == 2) {
        if (!strcmp(k, "enable")) C.enable = (int)v;
        else if (!strcmp(k, "gain")) C.gain = v;
        else if (!strcmp(k, "tau")) C.tau = v;
        else if (!strcmp(k, "sign")) C.sign = v;
        else if (!strcmp(k, "leanRef")) C.leanRef = v;
        else if (!strcmp(k, "log")) C.log = (int)v;
        else if (!strcmp(k, "src")) C.src = (int)v;
        else if (!strcmp(k, "probe")) C.probe = (int)v;
    }
    fclose(f);
}

// ---- API il2cpp (di-export libil2cpp.so) ----
typedef void*        (*t_domain_get)();
typedef void**       (*t_domain_get_assemblies)(void*, size_t*);
typedef void*        (*t_assembly_get_image)(void*);
typedef const char*  (*t_image_get_name)(void*);
typedef void*        (*t_class_from_name)(void*, const char*, const char*);
typedef void*        (*t_class_get_field)(void*, const char*);
typedef void         (*t_static_get)(void*, void*);
typedef void         (*t_static_set)(void*, void*);

static void* g_sideField = nullptr;
static t_static_get g_get = nullptr;
static t_static_set g_set = nullptr;

static float g_auto = 0.f, g_peak = 0.2f;
static int   g_tick = 0;

typedef void (*ChaseFn)(void*, float, float, float, float, bool, void*);
static ChaseFn orig_chase = nullptr, orig_chase_nw = nullptr;

static inline float clampf(float x, float a, float b) { return x < a ? a : (x > b ? b : x); }

// ---- API il2cpp: di thread worker hanya di-dlsym (tidak dipanggil). Pemanggilan pertama terjadi
// ---- di thread game saat kamera pertama kali di-update, ketika runtime il2cpp pasti sudah siap.
static t_domain_get g_dg = nullptr;
static t_domain_get_assemblies g_get_asm = nullptr;
static t_assembly_get_image g_asm_img = nullptr;
static t_image_get_name g_img_name = nullptr;
static t_class_from_name g_cls_name = nullptr;
static t_class_get_field g_cls_field = nullptr;
static bool g_resolved = false;
static void ResolveField() {
    g_resolved = true;
    if (!g_dg || !g_get_asm || !g_asm_img || !g_img_name || !g_cls_name || !g_cls_field || !g_get || !g_set) {
        LOGI("API il2cpp tidak lengkap"); return;
    }
    size_t n = 0; void** as = g_get_asm(g_dg(), &n);
    void* image = nullptr;
    for (size_t k = 0; k < n && as; k++) {
        void* im = g_asm_img(as[k]);
        if (im && !strcmp(g_img_name(im), "Assembly-CSharp.dll")) { image = im; break; }
    }
    if (!image) { LOGI("Assembly-CSharp tidak ditemukan (n=%zu)", n); return; }
    void* camcfg = g_cls_name(image, "", "CamCfg");
    g_sideField = camcfg ? g_cls_field(camcfg, "side") : nullptr;
    LOGI("CamCfg.side field=%p", g_sideField);
}

// hitung offset otomatis lalu tempelkan ke CamCfg.side selama kamera di-update
static int g_calls[2] = {0, 0};
static void Apply(int id, ChaseFn orig, void* self, float rdt, float by, float fx, float fz, bool racing, void* mi) {
    if (!g_resolved) ResolveField();
    float saved = 0.f; bool patched = false;
    int n = ++g_calls[id];
    if (C.enable && g_sideField && self) {
        void* rider = *(void**)((char*)self + OFF_RIDER);
        float leanRig = rider ? *(float*)((char*)rider + OFF_LEAN) : 0.f;
        float leanV   = *(float*)((char*)self + OFF_LEANV);
        float lean = C.src == 1 ? leanV : leanRig;
        if (C.log && (n <= 3 || n % 120 == 0))
            LOGI("fn=%d call#%d racing=%d rider=%p leanRig=%.4f leanV=%.4f peak=%.3f auto=%.3f",
                 id, n, (int)racing, rider, leanRig, leanV, g_peak, g_auto);
        if (isfinite(lean)) {
            if (fabsf(lean) > g_peak) g_peak = fabsf(lean);
            float ref = C.leanRef > 0.f ? C.leanRef : g_peak;
            float target = clampf(lean / ref, -1.f, 1.f) * C.gain * C.sign;
            if (C.probe) target = 0.4f;
            float a = (C.tau > 0.001f && rdt > 0.f) ? 1.f - expf(-rdt / C.tau) : 1.f;
            g_auto += (target - g_auto) * a;
            g_get(g_sideField, &saved);
            float nv = saved + g_auto;
            g_set(g_sideField, &nv);
            patched = true;
        }
    }
    orig(self, rdt, by, fx, fz, racing, mi);
    if (patched) g_set(g_sideField, &saved);   // kembalikan nilai manual
}
static void hook_chase(void* s, float a, float b, float c, float d, bool r, void* mi)    { Apply(0, orig_chase,    s, a, b, c, d, r, mi); }
static void hook_chase_nw(void* s, float a, float b, float c, float d, bool r, void* mi) { Apply(1, orig_chase_nw, s, a, b, c, d, r, mi); }


// ---- inline hook ARM64 buatan sendiri (tanpa library tambahan) ----
// Menimpa 16 byte awal fungsi: LDR X17,#8 ; BR X17 ; <alamat hook 64-bit>
// 4 instruksi asli disalin ke trampolin, lalu lompat ke fungsi+16.
// Aman hanya bila 4 instruksi awal tidak memakai alamat relatif (dicek lewat nilai yang diharapkan).
static bool InstallHook(void* target, void* hook, void** orig, const uint32_t expect[4]) {
    uint32_t* t = (uint32_t*)target;
    for (int i = 0; i < 4; i++)
        if (t[i] != expect[i]) { LOGI("instruksi awal tidak cocok (build berbeda?) @%p [%d]=%08x", target, i, t[i]); return false; }
    uint32_t* tramp = (uint32_t*)mmap(nullptr, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (tramp == MAP_FAILED) { LOGI("mmap trampolin gagal"); return false; }
    for (int i = 0; i < 4; i++) tramp[i] = t[i];
    uint64_t back = (uint64_t)target + 16;
    tramp[4] = 0x58000051;           // ldr x17, #8
    tramp[5] = 0xD61F0220;           // br  x17
    tramp[6] = (uint32_t)(back & 0xFFFFFFFFu);
    tramp[7] = (uint32_t)(back >> 32);
    __builtin___clear_cache((char*)tramp, (char*)(tramp + 8));
    *orig = (void*)tramp;

    long ps = sysconf(_SC_PAGESIZE);
    uintptr_t a = (uintptr_t)target & ~(uintptr_t)(ps - 1);
    uintptr_t e = ((uintptr_t)target + 16 + ps - 1) & ~(uintptr_t)(ps - 1);
    if (mprotect((void*)a, e - a, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) { LOGI("mprotect gagal"); return false; }
    t[2] = (uint32_t)((uint64_t)hook & 0xFFFFFFFFu);
    t[3] = (uint32_t)((uint64_t)hook >> 32);
    t[0] = 0x58000051;               // ldr x17, #8
    t[1] = 0xD61F0220;               // br  x17
    // urutan penulisan: data dulu (t[2],t[3]), baru instruksi lompat (t[0],t[1])
    mprotect((void*)a, e - a, PROT_READ | PROT_EXEC);
    __builtin___clear_cache((char*)target, (char*)target + 16);
    return true;
}

static void* worker(void*) {
    LoadCfg();
    LOGI("cammod dimuat. enable=%d gain=%.2f tau=%.2f sign=%.0f src=%d probe=%d", C.enable, C.gain, C.tau, C.sign, C.src, C.probe);
    // tunggu libil2cpp.so termuat (RTLD_NOLOAD = tidak memuat, hanya mengambil handle bila sudah ada)
    void* h = nullptr;
    for (int i = 0; i < 3000 && !h; i++) {
        h = dlopen("libil2cpp.so", RTLD_NOW | RTLD_NOLOAD);
        if (!h) usleep(100000);
    }
    if (!h) { LOGI("libil2cpp.so tidak termuat"); return nullptr; }
    sleep(3);   // beri waktu loader menyelesaikan pemuatan
    g_dg       = (t_domain_get)dlsym(h, "il2cpp_domain_get");
    g_get_asm  = (t_domain_get_assemblies)dlsym(h, "il2cpp_domain_get_assemblies");
    g_asm_img  = (t_assembly_get_image)dlsym(h, "il2cpp_assembly_get_image");
    g_img_name = (t_image_get_name)dlsym(h, "il2cpp_image_get_name");
    g_cls_name = (t_class_from_name)dlsym(h, "il2cpp_class_from_name");
    g_cls_field= (t_class_get_field)dlsym(h, "il2cpp_class_get_field_from_name");
    g_get      = (t_static_get)dlsym(h, "il2cpp_field_static_get_value");
    g_set      = (t_static_set)dlsym(h, "il2cpp_field_static_set_value");
    if (!g_dg) { LOGI("il2cpp_domain_get tidak ditemukan"); return nullptr; }

    Dl_info info; dladdr((void*)g_dg, &info);
    uintptr_t base = (uintptr_t)info.dli_fbase;
    static const uint32_t EXP_CHASE[4]    = {0xd10403ff, 0x6d063bef, 0x6d0733ed, 0x6d082beb};
    static const uint32_t EXP_CHASE_NW[4] = {0xd10243ff, 0x6d023bef, 0x6d0333ed, 0x6d042beb};
    bool ok1 = InstallHook((void*)(base + RVA_CHASE),    (void*)hook_chase,    (void**)&orig_chase,    EXP_CHASE);
    bool ok2 = InstallHook((void*)(base + RVA_CHASE_NW), (void*)hook_chase_nw, (void**)&orig_chase_nw, EXP_CHASE_NW);
    LOGI("hook ChaseCamera=%d ChaseCameraNoWob=%d base=%p", ok1, ok2, (void*)base);
    return nullptr;
}

__attribute__((constructor)) static void init() {
    pthread_t t; pthread_create(&t, nullptr, worker, nullptr); pthread_detach(t);
}
