// FlindPhys v6 - FiveM-style physics for FR Legends 0.4.9 (armeabi-v7a, ARM mode)
// Tires at 0% (slide) + torque/weight (speed push/drag) + optional no body damage.
// Nothing is patched at game start. Every piece has its own switch so a problem can be isolated:
//   tires0 / no damage : tiny code patches (verified first)
//   car hook           : hooks DriftCarV4.Update, READ-ONLY (debug numbers + hang watchdog)
//   apply torque/weight: the hook also changes the car's speed (clamped, finite-checked)
#include <jni.h>
#include <android/log.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <atomic>
#include <mutex>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/syscall.h>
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
static const Sig S_CHECKDROP   = {0xBA5854, 0xE92D47F0, 0xED2D8B0E}; // DamagePart.CheckDrop (void)
static const Sig S_NEEDDROP    = {0xBA4B74, 0xE92D4830, 0xE59F50A0}; // DamagePart.get_NeedDrop (bool)
static const Sig S_STARTDRIFT  = {0xB94B78, 0xE92D4830, 0xED2D8B04}; // CarMovementV2.startDrift (void) - the only way into drift mode
static const Sig S_GETFORWARD  = {0x2330CD4, 0xE92D4BF0, 0xE24DD038}; // UnityEngine.Transform.get_forward (Vector3, returned via pointer)

// DriftCarV4 fields (C_DV = inline DriveData struct, NOT a pointer)
constexpr uintptr_t C_DT = 0x2C, C_DV = 0x30, C_MOVEMENT = 0xF0;
// CarMovementV2: speed 0x34, velocity (unit direction vector) 0x38, acclFactor 0x94 (read only here)
constexpr uintptr_t M_SPEED = 0x34, M_VEL = 0x38, M_ACCL = 0x94, M_TRANSFORM = 0x2C;
// DriveData (inline at C_DV): throttle +0, brake +4, gear +0x10
constexpr uintptr_t D_BRAKE = 0x4, D_GEAR = 0x10;
constexpr float BRAKE_RATE = 2.5f; // speed lost per second at full brake (fraction)
constexpr float PUSH_K = 6.0f;   // extra forward acceleration per torque point above 1, at full throttle
constexpr float DRAG_K = 0.5f;   // slowdown per second per weight point above 1
constexpr float SPEED_CAP = 400.0f;

// ---- settings (set from Java) ----
static std::atomic<float> gWeight{1.0f}, gTorque{1.0f};
static std::atomic<bool>  gNoDamage{false}, gTire0{false}, gHookOn{false}, gApply{false}, gMaxGrip{false}, gBrake{false}, gFacing{false};
static std::atomic<int>   gStatus{0};
static std::atomic<int>   gErr{-1};     // Update hook install result (-1 = not tried, 0 = ok)
static std::mutex gMu;
static bool gInstalled = false, gHookInstalled = false;
static uintptr_t gBase = 0;
static bool gOkBreak = false, gOkDrop = false, gOkDeform = false, gOkCheck = false, gOkNeed = false, gOkStart = false;
static uint32_t gDropW0 = 0, gDropW1 = 0;

// ---- debug (shown in the menu) ----
static std::atomic<int>   gCalls{0}, gMainTid{0};
static std::atomic<float> gDbgSpd{0}, gDbgVel{0}, gDbgThr{0}, gDbgAcc{0};
static std::atomic<int>   gDbgMv{0};

// ---- crash / hang recorder: writes to <app data dir>/flindphys_crash.txt (menu shows it) ----
static char gCrashPath[256];
static struct sigaction gOld[32];
static volatile uintptr_t gSigPc, gSigLr, gSigSp;
static volatile int gSigGot;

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

static void writeReport(const char* text) {
    if (!gCrashPath[0]) return;
    int fd = open(gCrashPath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) { write(fd, text, strlen(text)); close(fd); }
}

static void crashHandler(int sig, siginfo_t* si, void* ctx) {
    ucontext_t* uc = (ucontext_t*)ctx;
    char pc[96], lr[96], b[600];
    describe((uintptr_t)uc->uc_mcontext.arm_pc, pc, sizeof pc);
    describe((uintptr_t)uc->uc_mcontext.arm_lr, lr, sizeof lr);
    snprintf(b, sizeof b, "CRASH sig=%d addr=%p\npc=%s\nlr=%s\nr0=%lx r1=%lx r2=%lx r3=%lx\nr4=%lx r5=%lx r6=%lx r7=%lx\ncalls=%d spd=%.1f thr=%.1f",
             sig, si ? si->si_addr : nullptr, pc, lr,
             (unsigned long)uc->uc_mcontext.arm_r0, (unsigned long)uc->uc_mcontext.arm_r1,
             (unsigned long)uc->uc_mcontext.arm_r2, (unsigned long)uc->uc_mcontext.arm_r3,
             (unsigned long)uc->uc_mcontext.arm_r4, (unsigned long)uc->uc_mcontext.arm_r5,
             (unsigned long)uc->uc_mcontext.arm_r6, (unsigned long)uc->uc_mcontext.arm_r7,
             gCalls.load(), gDbgSpd.load(), gDbgThr.load());
    writeReport(b);
    struct sigaction* o = &gOld[sig];
    if ((o->sa_flags & SA_SIGINFO) && o->sa_sigaction) { o->sa_sigaction(sig, si, ctx); return; }
    if (o->sa_handler && o->sa_handler != SIG_DFL && o->sa_handler != SIG_IGN) { o->sa_handler(sig); return; }
    signal(sig, SIG_DFL);
    raise(sig);
}

static void usr2Handler(int, siginfo_t*, void* ctx) {
    ucontext_t* uc = (ucontext_t*)ctx;
    gSigPc = uc->uc_mcontext.arm_pc; gSigLr = uc->uc_mcontext.arm_lr; gSigSp = uc->uc_mcontext.arm_sp;
    gSigGot = 1;
}

static void installRecorder() {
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
    struct sigaction u;
    memset(&u, 0, sizeof u);
    u.sa_sigaction = usr2Handler;
    u.sa_flags = SA_SIGINFO;
    sigemptyset(&u.sa_mask);
    sigaction(SIGUSR2, &u, nullptr);
}

// Hang watchdog: if the car hook stops being called for 4s, sample where the game thread is stuck.
static void* watchdog(void*) {
    int last = gCalls.load(), still = 0;
    bool reported = false;
    for (;;) {
        sleep(1);
        int c = gCalls.load();
        if (!gHookOn.load() || c != last) { last = c; still = 0; reported = false; continue; }
        if (++still < 4 || reported || c <= 0 || !gMainTid.load()) continue;
        gSigGot = 0;
        for (int k = 0; k < 3 && !gSigGot; k++) { syscall(__NR_tgkill, getpid(), gMainTid.load(), SIGUSR2); usleep(300000); }
        char pc[96] = "none", lr[96] = "none", b[600];
        if (gSigGot) { describe(gSigPc, pc, sizeof pc); describe(gSigLr, lr, sizeof lr); }
        snprintf(b, sizeof b, "HANG (car hook silent 4s)\npc=%s\nlr=%s\ncalls=%d spd=%.1f thr=%.1f accl=%.2f apply=%d tires0=%d",
                 pc, lr, c, gDbgSpd.load(), gDbgThr.load(), gDbgAcc.load(), (int)gApply.load(), (int)gTire0.load());
        writeReport(b);
        reported = true;
    }
    return nullptr;
}

// ---- car hook ----
typedef void (*GetFwdFn)(float* ret, void* transform, void* mi);
static GetFwdFn gGetFwd = nullptr; // Transform.get_forward, set when its opcodes match

// facing direction of the car on the ground plane (unit vector), from the car's own Transform
static bool headingOf(char* m, float* hx, float* hz) {
    if (!gGetFwd) return false;
    void* tr = *(void**)(m + M_TRANSFORM);
    if (!tr || ((uintptr_t)tr & 3)) return false;
    float f[3] = {0, 0, 0};
    gGetFwd(f, tr, nullptr);
    if (!isfinite(f[0]) || !isfinite(f[2])) return false;
    float l = sqrtf(f[0] * f[0] + f[2] * f[2]);
    if (l < 0.2f) return false;
    *hx = f[0] / l; *hz = f[2] / l;
    return true;
}

static void applyDrive(char* c, char* m) {
    float* spd = (float*)(m + M_SPEED);
    float* vel = (float*)(m + M_VEL);
    float t = gTorque.load(), w = gWeight.load();
    float thr = gDbgThr.load();
    if (!isfinite(*spd) || fabsf(*spd) > SPEED_CAP) return;
    float dt = *(float*)(c + C_DT);
    if (!(dt > 0.0005f && dt < 0.1f)) dt = 1.0f / 60.0f;

    if (gApply.load()) {
        float eff = t / w; // more torque = more, heavier = less
        if (eff > 1.0f && thr > 0.05f) {
            float a = (eff - 1.0f) * PUSH_K * (thr > 1.0f ? 1.0f : thr) * dt;
            float hx, hz;
            float pl = sqrtf(vel[0] * vel[0] + vel[2] * vel[2]);
            if (gFacing.load() && pl > 0.2f && headingOf(m, &hx, &hz)) {
                // push along where the car FACES (reverse gear pushes backwards), then re-derive speed + direction
                float sgn = (*(int*)(c + C_DV + D_GEAR) < 0) ? -1.0f : 1.0f;
                float nx = vel[0] * *spd + sgn * hx * a;
                float nz = vel[2] * *spd + sgn * hz * a;
                float ns = sqrtf(nx * nx + nz * nz);
                if (ns > 0.0001f && isfinite(ns)) {
                    vel[0] = nx / ns * pl;
                    vel[2] = nz / ns * pl;
                    *spd = ns;
                }
            } else {
                *spd += a; // classic push: along the travel direction (keeps sliding the way it travelled)
            }
        } else if (eff < 1.0f) {
            float k = 1.0f - (1.0f - eff) * DRAG_K * dt;                           // heavier: lose speed
            if (k > 0.5f) *spd *= k;
        }
    }

    // 0% brake: brakes keep working even when the tires have no grip
    if (gBrake.load()) {
        float brk = *(float*)(c + C_DV + D_BRAKE);
        if (brk > 0.05f && isfinite(brk)) {
            if (brk > 1.0f) brk = 1.0f;
            if (fabsf(*spd) < 0.3f) *spd = 0.0f;
            else { float k = 1.0f - BRAKE_RATE * brk * dt; *spd *= (k > 0.0f ? k : 0.0f); }
        }
    }
}

static void (*o_carUpdate)(void*, void*);
static void h_carUpdate(void* self, void* mi) {
    gCalls++;
    gMainTid = (int)syscall(__NR_gettid);
    if (gHookOn.load() && self) {
        char* c = (char*)self;
        void* mv = *(void**)(c + C_MOVEMENT);
        gDbgMv = (mv != nullptr);
        gDbgThr = *(float*)(c + C_DV); // DriveData is an inline struct: throttle is its first float
        if (mv && !((uintptr_t)mv & 3)) {
            char* m = (char*)mv;
            float* vel = (float*)(m + M_VEL);
            gDbgSpd = *(float*)(m + M_SPEED);
            gDbgVel = sqrtf(vel[0]*vel[0] + vel[1]*vel[1] + vel[2]*vel[2]);
            gDbgAcc = *(float*)(m + M_ACCL);
            if (gApply.load() || gBrake.load()) applyDrive(c, m);
        }
    }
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
    return gTrampPage;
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
    uintptr_t len = (((uintptr_t)t + 8 + 0xFFF) & ~(uintptr_t)0xFFF) - page;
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
static int gAppliedTire = 0, gAppliedDmg = 0, gAppliedGrip = 0;
static void applyPatches() {
    if (!gInstalled) return;
    int wantTire = gTire0.load() ? 1 : 0, wantDmg = gNoDamage.load() ? 1 : 0;
    if (gOkBreak && wantTire != gAppliedTire) {
        uint32_t* t = (uint32_t*)(gBase + S_TIRE_BROKEN.rva);
        if (wantTire) { writeWord(t + 1, 0xE12FFF1E); writeWord(t, 0xE3A00001); }
        else          { writeWord(t, S_TIRE_BROKEN.w0); writeWord(t + 1, S_TIRE_BROKEN.w1); }
        gAppliedTire = wantTire;
    }
    int wantGrip = gMaxGrip.load() ? 1 : 0;
    if (gOkStart && wantGrip != gAppliedGrip) {
        // MAX GRIP: startDrift returns immediately, so the car never enters drift mode (single atomic word)
        writeWord((uint32_t*)(gBase + S_STARTDRIFT.rva), wantGrip ? 0xE12FFF1E : S_STARTDRIFT.w0);
        gAppliedGrip = wantGrip;
    }
    if (wantDmg != gAppliedDmg) {
        if (gOkDrop)   writeWord((uint32_t*)(gBase + S_DROP.rva),   wantDmg ? 0xE12FFF1E : S_DROP.w0);   // bx lr
        if (gOkDeform) writeWord((uint32_t*)(gBase + S_DEFORM.rva), wantDmg ? 0xE12FFF1E : S_DEFORM.w0); // bx lr
        if (gOkCheck)  writeWord((uint32_t*)(gBase + S_CHECKDROP.rva), wantDmg ? 0xE12FFF1E : S_CHECKDROP.w0); // bx lr (void)
        if (gOkNeed) { // bool getter -> "mov r0,#0 ; bx lr"
            uint32_t* t = (uint32_t*)(gBase + S_NEEDDROP.rva);
            if (wantDmg) { writeWord(t + 1, 0xE12FFF1E); writeWord(t, 0xE3A00000); }
            else         { writeWord(t, S_NEEDDROP.w0); writeWord(t + 1, S_NEEDDROP.w1); }
        }
        gAppliedDmg = wantDmg;
    }
}

static void install() {
    std::lock_guard<std::mutex> lk(gMu);
    if (gInstalled) return;
    installRecorder(); // re-assert in case the game replaced our handler
    gBase = findBase("libil2cpp.so");
    if (!gBase) { LOGI("libil2cpp.so not found"); return; }
    int m = gStatus.load();
    gOkBreak  = verify(S_TIRE_BROKEN); if (gOkBreak)  m |= 1 << 0;
    gOkDrop   = verify(S_DROP);        if (gOkDrop)   m |= 1 << 2;
    { uint32_t* dp = (uint32_t*)(gBase + S_DROP.rva); gDropW0 = dp[0]; gDropW1 = dp[1]; }
    gOkDeform = verify(S_DEFORM);      if (gOkDeform) m |= 1 << 3;
    gOkCheck  = verify(S_CHECKDROP);   if (gOkCheck)  m |= 1 << 4;
    gOkNeed   = verify(S_NEEDDROP);    if (gOkNeed)   m |= 1 << 5;
    gOkStart  = verify(S_STARTDRIFT);  if (gOkStart)  m |= 1 << 6;
    gStatus = m;
    gInstalled = true;
    applyPatches();
    LOGI("installed, mask=0x%x", m);
}

static void installHook() {
    std::lock_guard<std::mutex> lk(gMu);
    if (gHookInstalled || !gInstalled) return;
    int e = InlineHook(S_CAR_UPDATE, (void*)h_carUpdate, (void**)&o_carUpdate);
    gErr = e;
    if (verify(S_GETFORWARD)) { gGetFwd = (GetFwdFn)(gBase + S_GETFORWARD.rva); gStatus = gStatus.load() | (1 << 7); }
    if (e == 0) {
        gHookInstalled = true;
        gStatus = gStatus.load() | (1 << 1);
        pthread_t th;
        pthread_create(&th, nullptr, watchdog, nullptr);
        pthread_detach(th);
    }
    LOGI("car hook result=%d", e);
}

extern "C" {
JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM*, void*) { installRecorder(); return JNI_VERSION_1_6; }
// float ids: 0 car weight, 1 car torque
JNIEXPORT void JNICALL Java_com_flind_menu_Native_setFloat(JNIEnv*, jclass, jint id, jfloat v) {
    if (id == 0 && v > 0.01f) gWeight = v;
    else if (id == 1 && v > 0.01f) gTorque = v;
}
// bool ids: 1 no body damage, 2 = install patches now, 3 tires at 0%, 4 car hook on/off, 5 apply torque/weight, 6 MAX GRIP (no drifting), 7 0% brake, 8 fixed physics (push follows facing)
JNIEXPORT void JNICALL Java_com_flind_menu_Native_setBool(JNIEnv*, jclass, jint id, jboolean v) {
    if (id == 1)      { gNoDamage = (v != 0); std::lock_guard<std::mutex> lk(gMu); applyPatches(); }
    else if (id == 3) { gTire0 = (v != 0);    std::lock_guard<std::mutex> lk(gMu); applyPatches(); }
    else if (id == 2 && v) install();
    else if (id == 4) { gHookOn = (v != 0); if (v) { install(); installHook(); } }
    else if (id == 5) { gApply = (v != 0); }
    else if (id == 6) { gMaxGrip = (v != 0);  std::lock_guard<std::mutex> lk(gMu); applyPatches(); }
    else if (id == 7) { gBrake = (v != 0); }
    else if (id == 8) { gFacing = (v != 0); }
}
JNIEXPORT jint JNICALL Java_com_flind_menu_Native_status(JNIEnv*, jclass) { return gStatus.load(); }
JNIEXPORT jstring JNICALL Java_com_flind_menu_Native_debug(JNIEnv* env, jclass) {
    char b[200];
    snprintf(b, sizeof b, "m=%x err=%d calls=%d mv=%d thr=%.1f spd=%.1f vel=%.1f accl=%.2f drop=%x/%x",
             gStatus.load(), gErr.load(), gCalls.load(), gDbgMv.load(), gDbgThr.load(), gDbgSpd.load(), gDbgVel.load(), gDbgAcc.load(),
             (unsigned)gDropW0, (unsigned)gDropW1);
    return env->NewStringUTF(b);
}
}
