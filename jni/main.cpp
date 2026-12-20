// FlindPhys v3 - FiveM-style physics + no-damage for FR Legends 0.4.9 (armeabi-v7a, ARM mode)
// Safer: nothing is patched at game start. Hooks go in only when you first touch the menu,
// every target's opcodes are verified first, and code pages never lose execute permission.
#include <jni.h>
#include <android/log.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <atomic>
#include <mutex>
#include <sys/mman.h>

#define TAG "FlindPhys"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)

// ---- RVAs + expected first two opcode words (libil2cpp.so, 0.4.9 armeabi-v7a) ----
struct Sig { uintptr_t rva; uint32_t w0, w1; };
static const Sig S_TIRE_BROKEN = {0xBE5108, 0xE5900018, 0xE3500000};
static const Sig S_TIRE_GRIP   = {0xBE50F8, 0xE5900020, 0xE12FFF1E};
static const Sig S_BOUNCE_STR  = {0xBDB708, 0xE59000E0, 0xE12FFF1E};
static const Sig S_BOUNCE_ROT  = {0xBDB710, 0xE59000E4, 0xE12FFF1E};
static const Sig S_CAR_UPDATE  = {0xBDCC24, 0xE92D4070, 0xED2D8B02};
static const Sig S_FRONT_FRIC  = {0xC40D38, 0xE92D4830, 0xED2D8B02};
static const Sig S_REAR_FRIC   = {0xC40D84, 0xE92D4830, 0xED2D8B02};
static const Sig S_DROP        = {0xBA42AC, 0xE92D48F0, 0xE24DD030};
static const Sig S_DEFORM      = {0xBA3C00, 0xE92D4FF0, 0xE24DD004};
static const Sig S_MASS        = {0xBDAD58, 0xE5900020, 0xE12FFF1E}; // DriftCarV4.get_Mass
static const Sig S_TORQUE      = {0xBE5408, 0xE5900044, 0xE12FFF1E}; // EngineV2.get_maxTorque
constexpr uintptr_t OFF_BounceSpeedLoss = 0xE8; // DriftCarV4.BounceSpeedLoss (float)

// ---- settings (set from Java) ----
static std::atomic<float> gGrip{1.0f}, gBounce{1.0f}, gBounceRot{1.0f}, gFric{1.0f};
static std::atomic<float> gWeight{1.0f}, gTorque{1.0f};
static std::atomic<float> gSpeedLoss{-1.0f}; // <0 = leave game value alone
static std::atomic<bool>  gNoBreak{false}, gNoDamage{false}, gTire0{false};
static std::atomic<int>   gStatus{0};
static std::mutex gMu;
static bool gInstalled = false;
static uintptr_t gBase = 0;
static bool gOkBreak = false, gOkDrop = false, gOkDeform = false;

// ---- hooks (float getters + car update) ----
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

static float (*o_mass)(void*);
static float h_mass(void* self) { return o_mass(self) * gWeight.load(); }
static float (*o_torque)(void*);
static float h_torque(void* self) { return o_torque(self) * gTorque.load(); }

// ---- memory helpers ----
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

static bool verify(const Sig& s) {
    uint32_t* t = (uint32_t*)(gBase + s.rva);
    return t[0] == s.w0 && t[1] == s.w1;
}

// Pages stay executable the whole time (RWX), so running threads never fault.
static bool writeWord(uint32_t* addr, uint32_t v) {
    uintptr_t page = (uintptr_t)addr & ~(uintptr_t)0xFFF;
    if (mprotect((void*)page, 0x2000, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) return false;
    *addr = v;
    __builtin___clear_cache((char*)addr, (char*)(addr + 1));
    mprotect((void*)page, 0x2000, PROT_READ | PROT_EXEC);
    return true;
}

// ARM-mode inline hook: first 8 bytes -> "ldr pc,[pc,#-4]; .word replace", trampoline keeps the originals.
static bool InlineHook(const Sig& s, void* replace, void** orig) {
    if (!verify(s)) return false;
    uint32_t* t = (uint32_t*)(gBase + s.rva);
    uint32_t* tr = (uint32_t*)mmap(nullptr, 4096, PROT_READ | PROT_WRITE | PROT_EXEC,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (tr == (uint32_t*)MAP_FAILED) return false;
    tr[0] = s.w0;
    tr[1] = s.w1;
    tr[2] = 0xE51FF004; // ldr pc, [pc, #-4]
    tr[3] = (uint32_t)(uintptr_t)t + 8;
    __builtin___clear_cache((char*)tr, (char*)(tr + 4));
    uintptr_t page = (uintptr_t)t & ~(uintptr_t)0xFFF;
    if (mprotect((void*)page, 0x2000, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) return false;
    t[1] = (uint32_t)(uintptr_t)replace;
    t[0] = 0xE51FF004;
    mprotect((void*)page, 0x2000, PROT_READ | PROT_EXEC);
    __builtin___clear_cache((char*)t, (char*)(t + 2));
    *orig = (void*)tr;
    return true;
}

// switches: plain patches, restored when switched off. Pages stay executable (RWX) the whole time.
// Tire modes: 0 normal, 1 never broken (r0=0), 2 always "0% tires" -> broken = true (slide mode).
static void applyTire() {
    if (!gOkBreak) return;
    uint32_t* t = (uint32_t*)(gBase + S_TIRE_BROKEN.rva);
    int mode = gTire0.load() ? 2 : (gNoBreak.load() ? 1 : 0);
    if (mode == 2)      { writeWord(t + 1, 0xE12FFF1E); writeWord(t, 0xE3A00001); } // bx lr ; mov r0,#1
    else if (mode == 1) { writeWord(t, 0xE3A00000); writeWord(t + 1, S_TIRE_BROKEN.w1); } // mov r0,#0
    else                { writeWord(t, S_TIRE_BROKEN.w0); writeWord(t + 1, S_TIRE_BROKEN.w1); }
}

static void applyPatches() {
    if (!gInstalled) return;
    applyTire();
    if (gOkDrop)   writeWord((uint32_t*)(gBase + S_DROP.rva),   gNoDamage.load() ? 0xE12FFF1E : S_DROP.w0);   // bx lr
    if (gOkDeform) writeWord((uint32_t*)(gBase + S_DEFORM.rva), gNoDamage.load() ? 0xE12FFF1E : S_DEFORM.w0); // bx lr
}

static void install() {
    std::lock_guard<std::mutex> lk(gMu);
    if (gInstalled) return;
    gBase = findBase("libil2cpp.so");
    if (!gBase) { LOGI("libil2cpp.so not found"); return; }
    int m = 0;
    if (InlineHook(S_TIRE_GRIP,  (void*)h_tireGrip,  (void**)&o_tireGrip))  m |= 1 << 1;
    if (InlineHook(S_BOUNCE_STR, (void*)h_bounceStr, (void**)&o_bounceStr)) m |= 1 << 2;
    if (InlineHook(S_BOUNCE_ROT, (void*)h_bounceRot, (void**)&o_bounceRot)) m |= 1 << 3;
    if (InlineHook(S_CAR_UPDATE, (void*)h_carUpdate, (void**)&o_carUpdate)) m |= 1 << 4;
    if (InlineHook(S_FRONT_FRIC, (void*)h_frontFric, (void**)&o_frontFric)) m |= 1 << 5;
    if (InlineHook(S_REAR_FRIC,  (void*)h_rearFric,  (void**)&o_rearFric))  m |= 1 << 6;
    if (InlineHook(S_MASS,       (void*)h_mass,      (void**)&o_mass))      m |= 1 << 9;
    if (InlineHook(S_TORQUE,     (void*)h_torque,    (void**)&o_torque))    m |= 1 << 10;
    gOkBreak  = verify(S_TIRE_BROKEN); if (gOkBreak)  m |= 1 << 0;
    gOkDrop   = verify(S_DROP);        if (gOkDrop)   m |= 1 << 7;
    gOkDeform = verify(S_DEFORM);      if (gOkDeform) m |= 1 << 8;
    gStatus = m;
    gInstalled = true;
    applyPatches();
    LOGI("installed, mask=0x%x (want 0x7ff)", m);
}

extern "C" {
JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM*, void*) { return JNI_VERSION_1_6; }
// float ids: 0 grip, 1 bounce strength, 2 bounce rotation, 3 speed loss (<0 off), 4 ground friction, 5 car weight, 6 car torque
JNIEXPORT void JNICALL Java_com_flind_menu_Native_setFloat(JNIEnv*, jclass, jint id, jfloat v) {
    switch (id) {
        case 0: gGrip = v; break;
        case 1: gBounce = v; break;
        case 2: gBounceRot = v; break;
        case 3: gSpeedLoss = v; break;
        case 4: gFric = v; break;
        case 5: gWeight = v; break;
        case 6: gTorque = v; break;
    }
}
// bool ids: 0 no tire break, 1 no body damage, 2 = install hooks now, 3 tires at 0% (slide)
JNIEXPORT void JNICALL Java_com_flind_menu_Native_setBool(JNIEnv*, jclass, jint id, jboolean v) {
    if (id == 0) { gNoBreak = (v != 0);  std::lock_guard<std::mutex> lk(gMu); applyPatches(); }
    else if (id == 1) { gNoDamage = (v != 0); std::lock_guard<std::mutex> lk(gMu); applyPatches(); }
    else if (id == 3) { gTire0 = (v != 0); std::lock_guard<std::mutex> lk(gMu); applyPatches(); }
    else if (id == 2 && v) install();
}
JNIEXPORT jint JNICALL Java_com_flind_menu_Native_status(JNIEnv*, jclass) { return gStatus.load(); }
}
