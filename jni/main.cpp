// FlindPhys - FiveM-style physics + no-damage for FR Legends 0.4.9 (armeabi-v7a, ARM mode)
// RVAs come from Il2CppDumper on the user's own build. They break if the game updates.
#include <jni.h>
#include <android/log.h>
#include <pthread.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <atomic>
#include <sys/mman.h>

#define TAG "FlindPhys"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)

// ---- RVAs (libil2cpp.so, 0.4.9 armeabi-v7a) ----
namespace rva {
constexpr uintptr_t Tire_get_tireBroken          = 0xBE5108;
constexpr uintptr_t Tire_get_tireGrip            = 0xBE50F8;
constexpr uintptr_t DriftCarV4_get_BounceStrength = 0xBDB708;
constexpr uintptr_t DriftCarV4_get_BounceRotation = 0xBDB710;
constexpr uintptr_t DriftCarV4_Update            = 0xBDCC24;
constexpr uintptr_t Suspension_get_FrontFric     = 0xC40D38;
constexpr uintptr_t Suspension_get_RearFric      = 0xC40D84;
constexpr uintptr_t DamagePart_Drop              = 0xBA42AC;
constexpr uintptr_t DamagePart_ApplyDeform       = 0xBA3C00;
}
constexpr uintptr_t OFF_BounceSpeedLoss = 0xE8; // DriftCarV4.BounceSpeedLoss (float)

// ---- settings (set from Java) ----
static std::atomic<float> gGrip{1.0f}, gBounce{1.0f}, gBounceRot{1.0f}, gFric{1.0f};
static std::atomic<float> gSpeedLoss{-1.0f}; // <0 = leave game value alone
static std::atomic<bool>  gNoBreak{false}, gNoDamage{false};
static std::atomic<int>   gStatus{0};

// ---- hooks ----
static bool  (*o_tireBroken)(void*);
static bool  h_tireBroken(void* self) { return gNoBreak.load() ? false : o_tireBroken(self); }

static float (*o_tireGrip)(void*);
static float h_tireGrip(void* self) { return o_tireGrip(self) * gGrip.load(); }

static float (*o_bounceStr)(void*);
static float h_bounceStr(void* self) { return o_bounceStr(self) * gBounce.load(); }

static float (*o_bounceRot)(void*);
static float h_bounceRot(void* self) { return o_bounceRot(self) * gBounceRot.load(); }

static void  (*o_carUpdate)(void*, void*);
static void  h_carUpdate(void* self, void* mi) {
    float v = gSpeedLoss.load();
    if (v >= 0.0f && self) *(float*)((char*)self + OFF_BounceSpeedLoss) = v;
    o_carUpdate(self, mi);
}

static float (*o_frontFric)(void*);
static float h_frontFric(void* self) { return o_frontFric(self) * gFric.load(); }
static float (*o_rearFric)(void*);
static float h_rearFric(void* self) { return o_rearFric(self) * gFric.load(); }

static void  (*o_drop)(void*);
static void  h_drop(void* self) { if (!gNoDamage.load()) o_drop(self); }

static void  (*o_deform)(void*, void*, void*);
static void  h_deform(void* self, void* dd, void* mi) { if (!gNoDamage.load()) o_deform(self, dd, mi); }

// ---- install ----
static uintptr_t findBase(const char* lib) {
    FILE* f = fopen("/proc/self/maps", "r");
    if (!f) return 0;
    char line[512];
    uintptr_t base = 0;
    while (fgets(line, sizeof line, f)) {
        if (!strstr(line, lib)) continue;
        unsigned long s, e, off;
        if (sscanf(line, "%lx-%lx %*4s %lx", &s, &e, &off) == 3 && off == 0) { base = s; break; }
    }
    fclose(f);
    return base;
}

// Minimal ARM-mode inline hook (all targets start with non-PC-relative instructions).
// Overwrites the first 8 bytes with "ldr pc,[pc,#-4]; .word replace" and builds a
// trampoline holding the stolen 8 bytes + a jump back to target+8.
static int InlineHook(void* target, void* replace, void** orig) {
    uint32_t* t = (uint32_t*)target;
    uint32_t* tr = (uint32_t*)mmap(nullptr, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (tr == (uint32_t*)MAP_FAILED) return -1;
    tr[0] = t[0];
    tr[1] = t[1];
    tr[2] = 0xE51FF004; // ldr pc, [pc, #-4]
    tr[3] = (uint32_t)(uintptr_t)t + 8;
    __builtin___clear_cache((char*)tr, (char*)(tr + 4));
    uintptr_t page = (uintptr_t)t & ~(uintptr_t)0xFFF;
    if (mprotect((void*)page, 0x2000, PROT_READ | PROT_WRITE) != 0) return -2;
    t[0] = 0xE51FF004;
    t[1] = (uint32_t)(uintptr_t)replace;
    mprotect((void*)page, 0x2000, PROT_READ | PROT_EXEC);
    __builtin___clear_cache((char*)t, (char*)(t + 2));
    *orig = (void*)tr;
    return 0;
}

#define INSTALL(bit, rv, hk, orig)                                                   \
    do {                                                                              \
        void* a = (void*)(base + (rv));                                               \
        if (InlineHook(a, (void*)(hk), (void**)&(orig)) == 0) gStatus |= (1 << (bit)); \
        else LOGI("hook %d failed", (bit));                                           \
    } while (0)

static void* worker(void*) {
    uintptr_t base = 0;
    for (int i = 0; i < 600 && !(base = findBase("libil2cpp.so")); i++) usleep(200000);
    if (!base) { LOGI("libil2cpp.so not found"); return nullptr; }
    sleep(3); // let il2cpp finish initialising
    LOGI("il2cpp base = %p", (void*)base);
    INSTALL(0, rva::Tire_get_tireBroken,           h_tireBroken, o_tireBroken);
    INSTALL(1, rva::Tire_get_tireGrip,             h_tireGrip,   o_tireGrip);
    INSTALL(2, rva::DriftCarV4_get_BounceStrength, h_bounceStr,  o_bounceStr);
    INSTALL(3, rva::DriftCarV4_get_BounceRotation, h_bounceRot,  o_bounceRot);
    INSTALL(4, rva::DriftCarV4_Update,             h_carUpdate,  o_carUpdate);
    INSTALL(5, rva::Suspension_get_FrontFric,      h_frontFric,  o_frontFric);
    INSTALL(6, rva::Suspension_get_RearFric,       h_rearFric,   o_rearFric);
    INSTALL(7, rva::DamagePart_Drop,               h_drop,       o_drop);
    INSTALL(8, rva::DamagePart_ApplyDeform,        h_deform,     o_deform);
    LOGI("hooks installed, mask=0x%x (want 0x1ff)", gStatus.load());
    return nullptr;
}

extern "C" {
JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM*, void*) {
    pthread_t t;
    pthread_create(&t, nullptr, worker, nullptr);
    pthread_detach(t);
    return JNI_VERSION_1_6;
}
// float ids: 0 grip, 1 bounce strength, 2 bounce rotation, 3 speed loss (<0 off), 4 ground friction
JNIEXPORT void JNICALL Java_com_flind_menu_Native_setFloat(JNIEnv*, jclass, jint id, jfloat v) {
    switch (id) {
        case 0: gGrip = v; break;
        case 1: gBounce = v; break;
        case 2: gBounceRot = v; break;
        case 3: gSpeedLoss = v; break;
        case 4: gFric = v; break;
    }
}
// bool ids: 0 no tire break, 1 no body damage
JNIEXPORT void JNICALL Java_com_flind_menu_Native_setBool(JNIEnv*, jclass, jint id, jboolean v) {
    if (id == 0) gNoBreak = (v != 0);
    else if (id == 1) gNoDamage = (v != 0);
}
JNIEXPORT jint JNICALL Java_com_flind_menu_Native_status(JNIEnv*, jclass) { return gStatus.load(); }
}
