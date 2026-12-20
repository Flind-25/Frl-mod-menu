// FlindPhys v5.2 - FiveM-style physics for FR Legends 0.4.9 (armeabi-v7a, ARM mode)
// Tires at 0% (slide) + car weight + car torque (works even with no grip) + optional no body damage.
// Nothing is patched at game start: it all goes in when you first touch the menu,
// every target's opcodes are verified first, and code pages never lose execute permission.
#include <jni.h>
#include <android/log.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <atomic>
#include <mutex>
#include <sys/mman.h>
#include <signal.h>
#include <ucontext.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>

#define TAG "FlindPhys"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)

// ---- RVAs + expected first two opcode words (libil2cpp.so, 0.4.9 armeabi-v7a) ----
struct Sig { uintptr_t rva; uint32_t w0, w1; };
static const Sig S_TIRE_BROKEN = {0xBE5108, 0xE5900018, 0xE3500000}; // Tire.get_tireBroken
static const Sig S_CAR_UPDATE  = {0xBDCC24, 0xE92D4070, 0xED2D8B02}; // DriftCarV4.Update
static const Sig S_DROP        = {0xBA42AC, 0xE92D48F0, 0xE24DD030}; // DamagePart.Drop
static const Sig S_DEFORM      = {0xBA3C00, 0xE92D4FF0, 0xE24DD004}; // DamagePart.ApplyDeform

// DriftCarV4 fields
constexpr uintptr_t C_DT = 0x2C, C_DV = 0x30, C_ENGINE = 0x54, C_MOVEDIR = 0x60, C_MOVEMENT = 0xF0;
// DriveData: throttle (float) at +0x0.  EngineV2: maxTorque at 0x44.
// CarMovementV2: speed 0x34, velocity(Vector3) 0x38, acclFactor 0x94 (= 24/mass + curve(bhp), see setBHPAndMass)
constexpr uintptr_t M_SPEED = 0x34, M_VEL = 0x38, M_ACCL = 0x94, E_MAXTORQUE = 0x44;
constexpr float PUSH_K = 6.0f; // extra forward acceleration (m/s^2) per torque point above 1, at full throttle

// ---- settings (set from Java) ----
static std::atomic<float> gWeight{1.0f}, gTorque{1.0f};
static std::atomic<bool>  gNoDamage{false}, gTire0{false};
static std::atomic<int>   gStatus{0};
static std::atomic<int>   gErr{0};     // InlineHook result for Update (0 = ok)
static std::mutex gMu;
static bool gInstalled = false;
static uintptr_t gBase = 0;
static bool gOkBreak = false, gOkDrop = false, gOkDeform = false;

// ---- debug (shown in the menu) ----
static std::atomic<int>   gCalls{0};
static std::atomic<float> gDbgSpd{0}, gDbgVel{0}, gDbgThr{0}, gDbgAccBase{0}, gDbgAccEff{0};
static std::atomic<int>   gDbgMv{0};

// ---- crash recorder: writes where the game died to <app data dir>/flindphys_crash.txt (menu shows it) ----
static char gCrashPath[256];
static struct sigaction gOld[32];

static void describe(uintptr_t a, char* out, size_t n) {
    snprintf(out, n, "%08lx", (unsigned long)a);
    FILE* f = fopen("/proc/self/maps", "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        unsigned long s0, e0, off;
        if (sscanf(line, "%lx-%lx %*4s %lx", &s0, &e0, &off) != 3) continue;
        if (a >= s0 && a < e0) {
            const char* name = strrchr(line, '/');
            char nm[64] = "?";
            if (name) { name++; size_t k = 0; while (name[k] && name[k] != '\n' && k < 63) { nm[k] = name[k]; k++; } nm[k] = 0; }
            snprintf(out, n, "%s+0x%lx", nm, (unsigned long)(a - s0 + off));
            break;
        }
    }
    fclose(f);
}

static void crashHandler(int sig, siginfo_t* si, void* ctx) {
    ucontext_t* uc = (ucontext_t*)ctx;
    int fd = open(gCrashPath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        char pc[96], lr[96], b[600];
        describe((uintptr_t)uc->uc_mcontext.arm_pc, pc, sizeof pc);
        describe((uintptr_t)uc->uc_mcontext.arm_lr, lr, sizeof lr);
        snprintf(b, sizeof b, "sig=%d addr=%p\npc=%s\nlr=%s\nr0=%lx r1=%lx r2=%lx r3=%lx\nr4=%lx r5=%lx r6=%lx r7=%lx\ncalls=%d spd=%.1f thr=%.1f",
                 sig, si ? si->si_addr : nullptr, pc, lr,
                 (unsigned long)uc->uc_mcontext.arm_r0, (unsigned long)uc->uc_mcontext.arm_r1,
                 (unsigned long)uc->uc_mcontext.arm_r2, (unsigned long)uc->uc_mcontext.arm_r3,
                 (unsigned long)uc->uc_mcontext.arm_r4, (unsigned long)uc->uc_mcontext.arm_r5,
                 (unsigned long)uc->uc_mcontext.arm_r6, (unsigned long)uc->uc_mcontext.arm_r7,
                 gCalls.load(), gDbgSpd.load(), gDbgThr.load());
        write(fd, b, strlen(b));
        close(fd);
    }
    struct sigaction* o = &gOld[sig];
    if ((o->sa_flags & SA_SIGINFO) && o->sa_sigaction) { o->sa_sigaction(sig, si, ctx); return; }
    if (o->sa_handler && o->sa_handler != SIG_DFL && o->sa_handler != SIG_IGN) { o->sa_handler(sig); return; }
    signal(sig, SIG_DFL);
    raise(sig);
}

static void installCrashRecorder() {
    if (!gCrashPath[0]) {
        char pkg[128] = {0};
        FILE* f = fopen("/proc/self/cmdline", "r");
        if (f) { size_t n = fread(pkg, 1, sizeof pkg - 1, f); pkg[n] = 0; fclose(f); }
        if (!pkg[0]) return;
        snprintf(gCrashPath, sizeof gCrashPath, "/data/data/%s/flindphys_crash.txt", pkg);
    }
    const int sigs[] = {SIGSEGV, SIGBUS, SIGILL, SIGABRT, SIGFPE};
    for (int sg : sigs) {
        struct sigaction cur;
        if (sigaction(sg, nullptr, &cur) == 0 && (cur.sa_flags & SA_SIGINFO) && cur.sa_sigaction == crashHandler) continue;
        struct sigaction na;
        memset(&na, 0, sizeof na);
        na.sa_sigaction = crashHandler;
        na.sa_flags = SA_SIGINFO;
        sigemptyset(&na.sa_mask);
        sigaction(sg, &na, &gOld[sg]);
    }
}

// ---- base-tracking: the game's own value is remembered, then we write base*multiplier ----
struct Rec { void* obj; float base; float last; };
static Rec gAcc[16], gEng[16];

static float scaled(Rec* arr, void* obj, float* f, float mul, float* baseOut) {
    float cur = *f;
    Rec* r = nullptr;
    for (int i = 0; i < 16; i++) if (arr[i].obj == obj) { r = &arr[i]; break; }
    if (!r) {
        for (int i = 0; i < 16; i++) if (!arr[i].obj) { r = &arr[i]; break; }
        if (!r) return cur;
        r->obj = obj; r->base = cur; r->last = cur;
    } else if (cur != r->last) {
        r->base = cur; // the game rewrote it (new car / reload) -> new base
    }
    float want = r->base * mul;
    if (!isfinite(want)) return cur;
    *f = want; r->last = want;
    *baseOut = r->base;
    return want;
}

static void applyDrive(void* self) {
    if (!self) return;
    char* c = (char*)self;
    void* mv  = *(void**)(c + C_MOVEMENT);
    void* eng = *(void**)(c + C_ENGINE);
    float t = gTorque.load(), w = gWeight.load();
    float mul = t / w; // heavier = less acceleration, more torque = more
    gDbgMv = (mv != nullptr);
    (void)eng; // engine.maxTorque scaling removed: not verified, acclFactor below is the real knob
    if (!mv || ((uintptr_t)mv & 3)) return;
    char* m = (char*)mv;
    float base = 0;
    float eff = scaled(gAcc, mv, (float*)(m + M_ACCL), mul, &base);
    gDbgAccBase = base; gDbgAccEff = eff;

    float* spd = (float*)(m + M_SPEED);
    float* vel = (float*)(m + M_VEL);
    float vlen = sqrtf(vel[0]*vel[0] + vel[1]*vel[1] + vel[2]*vel[2]);
    void* dv = *(void**)(c + C_DV);
    float thr = (dv && !((uintptr_t)dv & 3)) ? *(float*)dv : 0.0f;
    gDbgSpd = *spd; gDbgVel = vlen; gDbgThr = thr;

    // Direct forward push on the scalar speed (velocity is a unit direction vector: never touched).
    // Works even when the tires give no traction at all.
    if (t > 1.0f && thr > 0.05f && isfinite(thr) && isfinite(*spd) && fabsf(*spd) < 1000.0f) {
        float dt = *(float*)(c + C_DT);
        if (!(dt > 0.0005f && dt < 0.1f)) dt = 1.0f / 60.0f;
        float a = (t - 1.0f) * PUSH_K * (thr > 1.0f ? 1.0f : thr) / w * dt;
        if (isfinite(a)) *spd += a;
    }
}

static void (*o_carUpdate)(void*, void*);
static void h_carUpdate(void* self, void* mi) {
    gCalls++;
    applyDrive(self);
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
    uintptr_t page = (uintptr_t)addr & ~(uintptr_t)0xFFF; // a 4-byte aligned word never crosses a page
    if (mprotect((void*)page, 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) return false;
    *addr = v;
    __builtin___clear_cache((char*)addr, (char*)(addr + 1));
    mprotect((void*)page, 0x1000, PROT_READ | PROT_EXEC);
    return true;
}

// Trampoline memory: never writable+executable at the same time (some phones refuse that).
alignas(4096) static uint32_t gTrampPage[1024];
static uint32_t* allocTramp() {
    uint32_t* p = (uint32_t*)mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p != (uint32_t*)MAP_FAILED) return p;
    return gTrampPage; // fallback: a page inside this lib
}

// ARM-mode inline hook: first 8 bytes -> "ldr pc,[pc,#-4]; .word replace", trampoline keeps the originals.
// returns 0 ok, 1 opcode mismatch, 3 trampoline protect failed, 4 target protect failed
static int InlineHook(const Sig& s, void* replace, void** orig) {
    if (!verify(s)) return 1;
    uint32_t* t = (uint32_t*)(gBase + s.rva);
    uint32_t* tr = allocTramp();
    tr[0] = s.w0;
    tr[1] = s.w1;
    tr[2] = 0xE51FF004; // ldr pc, [pc, #-4]
    tr[3] = (uint32_t)(uintptr_t)t + 8;
    if (mprotect((void*)((uintptr_t)tr & ~(uintptr_t)0xFFF), 4096, PROT_READ | PROT_EXEC) != 0) return 3;
    __builtin___clear_cache((char*)tr, (char*)(tr + 4));
    uintptr_t page = (uintptr_t)t & ~(uintptr_t)0xFFF;
    uintptr_t len = (((uintptr_t)t + 8 + 0xFFF) & ~(uintptr_t)0xFFF) - page; // only the page(s) the 8 bytes touch
    if (mprotect((void*)page, len, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) return 4;
    t[1] = (uint32_t)(uintptr_t)replace;
    t[0] = 0xE51FF004;
    mprotect((void*)page, len, PROT_READ | PROT_EXEC);
    __builtin___clear_cache((char*)t, (char*)(t + 2));
    *orig = (void*)tr;
    return 0;
}

// Tires at 0%: get_tireBroken always returns true ("bx lr ; mov r0,#1"), restored when switched off.
// Only touches memory when a switch actually changed.
static int gAppliedTire = 0, gAppliedDmg = 0;
static void applyPatches() {
    if (!gInstalled) return;
    int wantTire = gTire0.load() ? 1 : 0, wantDmg = gNoDamage.load() ? 1 : 0;
    if (gOkBreak && wantTire != gAppliedTire) {
        uint32_t* t = (uint32_t*)(gBase + S_TIRE_BROKEN.rva);
        if (wantTire) { writeWord(t + 1, 0xE12FFF1E); writeWord(t, 0xE3A00001); }
        else          { writeWord(t, S_TIRE_BROKEN.w0); writeWord(t + 1, S_TIRE_BROKEN.w1); }
        gAppliedTire = wantTire;
    }
    if (wantDmg != gAppliedDmg) {
        if (gOkDrop)   writeWord((uint32_t*)(gBase + S_DROP.rva),   wantDmg ? 0xE12FFF1E : S_DROP.w0);   // bx lr
        if (gOkDeform) writeWord((uint32_t*)(gBase + S_DEFORM.rva), wantDmg ? 0xE12FFF1E : S_DEFORM.w0); // bx lr
        gAppliedDmg = wantDmg;
    }
}

static void install() {
    std::lock_guard<std::mutex> lk(gMu);
    if (gInstalled) return;
    installCrashRecorder(); // re-assert in case the game replaced our handler
    gBase = findBase("libil2cpp.so");
    if (!gBase) { LOGI("libil2cpp.so not found"); return; }
    int m = 0;
    gOkBreak  = verify(S_TIRE_BROKEN); if (gOkBreak)  m |= 1 << 0;
    int e = InlineHook(S_CAR_UPDATE, (void*)h_carUpdate, (void**)&o_carUpdate);
    gErr = e; if (e == 0) m |= 1 << 1;
    gOkDrop   = verify(S_DROP);        if (gOkDrop)   m |= 1 << 2;
    gOkDeform = verify(S_DEFORM);      if (gOkDeform) m |= 1 << 3;
    gStatus = m;
    gInstalled = true;
    applyPatches();
    LOGI("installed, mask=0x%x (want 0xf), updateHookErr=%d", m, e);
}

extern "C" {
JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM*, void*) { installCrashRecorder(); return JNI_VERSION_1_6; }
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
JNIEXPORT jstring JNICALL Java_com_flind_menu_Native_debug(JNIEnv* env, jclass) {
    char b[160];
    snprintf(b, sizeof b, "m=%x err=%d calls=%d mv=%d thr=%.1f spd=%.1f vel=%.1f accl=%.2f>%.2f",
             gStatus.load(), gErr.load(), gCalls.load(), gDbgMv.load(), gDbgThr.load(), gDbgSpd.load(), gDbgVel.load(),
             gDbgAccBase.load(), gDbgAccEff.load());
    return env->NewStringUTF(b);
}
}
