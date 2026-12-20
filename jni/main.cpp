// FlindPhys v4 - FiveM-style physics for FR Legends 0.4.9 (armeabi-v7a, ARM mode)
// Tires at 0% (slide) + car weight + car torque + optional no body damage.
// Nothing is patched at game start: it all goes in when you first touch the menu,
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
static const Sig S_TIRE_BROKEN = {0xBE5108, 0xE5900018, 0xE3500000}; // Tire.get_tireBroken
static const Sig S_CAR_UPDATE  = {0xBDCC24, 0xE92D4070, 0xED2D8B02}; // DriftCarV4.Update
static const Sig S_DROP        = {0xBA42AC, 0xE92D48F0, 0xE24DD030}; // DamagePart.Drop
static const Sig S_DEFORM      = {0xBA3C00, 0xE92D4FF0, 0xE24DD004}; // DamagePart.ApplyDeform
constexpr uintptr_t OFF_ENGINE    = 0x54; // DriftCarV4.engine (EngineV2*)
constexpr uintptr_t OFF_MAXTORQUE = 0x44; // EngineV2.maxTorque (float), read directly by EngineV2.Tick

// ---- settings (set from Java) ----
static std::atomic<float> gWeight{1.0f}, gTorque{1.0f};
static std::atomic<bool>  gNoDamage{false}, gTire0{false};
static std::atomic<int>   gStatus{0};
static std::mutex gMu;
static bool gInstalled = false;
static uintptr_t gBase = 0;
static bool gOkBreak = false, gOkDrop = false, gOkDeform = false;

// ---- engine torque: written every frame, with the game's own value remembered as "base" ----
struct Rec { void* eng; float base; float last; };
static Rec gRec[16];

static void applyEngine(void* self) {
    if (!self) return;
    void* eng = *(void**)((char*)self + OFF_ENGINE);
    if (!eng || ((uintptr_t)eng & 3)) return;
    float* f = (float*)((char*)eng + OFF_MAXTORQUE);
    float cur = *f;
    Rec* r = nullptr;
    for (auto& x : gRec) if (x.eng == eng) { r = &x; break; }
    if (!r) {
        for (auto& x : gRec) if (!x.eng) { r = &x; break; }
        if (!r) return;
        r->eng = eng; r->base = cur; r->last = cur;
    } else if (cur != r->last) {
        r->base = cur; // the game rewrote it (new car / reload) -> new base
    }
    float want = r->base * gTorque.load() / gWeight.load(); // heavier = less acceleration
    *f = want;
    r->last = want;
}

static void (*o_carUpdate)(void*, void*);
static void h_carUpdate(void* self, void* mi) {
    applyEngine(self);
    o_carUpdate(self, mi);
}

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

// Tires at 0%: get_tireBroken always returns true ("bx lr ; mov r0,#1"), restored when switched off.
static void applyPatches() {
    if (!gInstalled) return;
    if (gOkBreak) {
        uint32_t* t = (uint32_t*)(gBase + S_TIRE_BROKEN.rva);
        if (gTire0.load()) { writeWord(t + 1, 0xE12FFF1E); writeWord(t, 0xE3A00001); }
        else               { writeWord(t, S_TIRE_BROKEN.w0); writeWord(t + 1, S_TIRE_BROKEN.w1); }
    }
    if (gOkDrop)   writeWord((uint32_t*)(gBase + S_DROP.rva),   gNoDamage.load() ? 0xE12FFF1E : S_DROP.w0);   // bx lr
    if (gOkDeform) writeWord((uint32_t*)(gBase + S_DEFORM.rva), gNoDamage.load() ? 0xE12FFF1E : S_DEFORM.w0); // bx lr
}

static void install() {
    std::lock_guard<std::mutex> lk(gMu);
    if (gInstalled) return;
    gBase = findBase("libil2cpp.so");
    if (!gBase) { LOGI("libil2cpp.so not found"); return; }
    int m = 0;
    gOkBreak  = verify(S_TIRE_BROKEN); if (gOkBreak)  m |= 1 << 0;
    if (InlineHook(S_CAR_UPDATE, (void*)h_carUpdate, (void**)&o_carUpdate)) m |= 1 << 1;
    gOkDrop   = verify(S_DROP);        if (gOkDrop)   m |= 1 << 2;
    gOkDeform = verify(S_DEFORM);      if (gOkDeform) m |= 1 << 3;
    gStatus = m;
    gInstalled = true;
    applyPatches();
    LOGI("installed, mask=0x%x (want 0xf)", m);
}

extern "C" {
JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM*, void*) { return JNI_VERSION_1_6; }
// float ids: 0 car weight, 1 car torque
JNIEXPORT void JNICALL Java_com_flind_menu_Native_setFloat(JNIEnv*, jclass, jint id, jfloat v) {
    if (id == 0 && v > 0.01f) gWeight = v;
    else if (id == 1 && v > 0.01f) gTorque = v;
}
// bool ids: 1 no body damage, 2 = install hooks now, 3 tires at 0%
JNIEXPORT void JNICALL Java_com_flind_menu_Native_setBool(JNIEnv*, jclass, jint id, jboolean v) {
    if (id == 1)      { gNoDamage = (v != 0); std::lock_guard<std::mutex> lk(gMu); applyPatches(); }
    else if (id == 3) { gTire0 = (v != 0);    std::lock_guard<std::mutex> lk(gMu); applyPatches(); }
    else if (id == 2 && v) install();
}
JNIEXPORT jint JNICALL Java_com_flind_menu_Native_status(JNIEnv*, jclass) { return gStatus.load(); }
}
