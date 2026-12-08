#include <jni.h>
#include <android/log.h>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>

#include "zygisk.hpp"
#include "dobby.h"

#define LOG_TAG "FFMod"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

static constexpr const char *TARGET_PACKAGE = "com.dts.freefireth";

// === BO RVA ARM64 DA CHOT ===
static constexpr uintptr_t RVA_PLAYER_ONUPDATE           = 0x6f4f9b0;
static constexpr uintptr_t RVA_PLAYER_IS_LOCAL_PLAYER    = 0x6ef7208;
static constexpr uintptr_t RVA_PLAYER_IS_LOCAL_TEAMMATE  = 0x6f4720c;
static constexpr uintptr_t RVA_PLAYER_GET_CUR_HP         = 0x6f92d84;
static constexpr uintptr_t RVA_PLAYER_GET_IS_DIEING      = 0x6f157c0;
static constexpr uintptr_t RVA_PLAYER_GET_HEAD_BONE_TF   = 0x6f2f4b8;
static constexpr uintptr_t RVA_PLAYER_GET_MAIN_CAM_TF    = 0x6f26c3c;
static constexpr uintptr_t RVA_TRANSFORM_GET_POS_INJ     = 0x9fe5ac4;

static constexpr float   MAX_SCAN_DISTANCE = 150.0f;
static constexpr int64_t LOCAL_TTL_MS      = 300;
static constexpr int64_t LOG_INTERVAL_MS   = 1000;

struct Vector3 {
    float x;
    float y;
    float z;
};

// Dinh nghia kieu con tro ham IL2CPP (ARM64)
using FnPlayerOnUpdate      = void (*)(void *, float, float, const void *);
using FnPlayerIsLocal       = uint8_t (*)(void *, const void *);
using FnPlayerIsTeammate    = uint8_t (*)(void *, uint8_t, const void *);
using FnPlayerGetCurHP      = int32_t (*)(void *, const void *);
using FnPlayerGetIsDieing   = uint8_t (*)(void *, const void *);
using FnPlayerGetTransform  = void *(*)(void *, const void *);
using FnTransformGetPosInj  = void (*)(void *, Vector3 *, const void *);

static FnPlayerOnUpdate     orig_Player_OnUpdate          = nullptr;
static FnPlayerIsLocal      fn_Player_IsLocalPlayer       = nullptr;
static FnPlayerIsTeammate   fn_Player_IsLocalTeammate     = nullptr;
static FnPlayerGetCurHP     fn_Player_get_CurHP           = nullptr;
static FnPlayerGetIsDieing  fn_Player_get_IsDieing        = nullptr;
static FnPlayerGetTransform fn_Player_get_HeadBoneTF      = nullptr;
static FnPlayerGetTransform fn_Player_GetRuntimeMainCamTF = nullptr;
static FnTransformGetPosInj fn_Transform_get_pos_Injected = nullptr;

// Trang thai doc toa do trong tran (chi chay tren Main Thread cua Unity)
static void   *g_local_player       = nullptr;
static int64_t g_local_last_seen_ms = 0;
static int64_t g_last_log_ms        = 0;

static bool    g_has_best  = false;
static float   g_best_dist = MAX_SCAN_DISTANCE;
static Vector3 g_best_cam  = {0.0f, 0.0f, 0.0f};
static Vector3 g_best_head = {0.0f, 0.0f, 0.0f};

static int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

static bool read_pos(void *tf, Vector3 &out) {
    if (!tf || !fn_Transform_get_pos_Injected) return false;
    out = {0.0f, 0.0f, 0.0f};
    fn_Transform_get_pos_Injected(tf, &out, nullptr);
    return std::isfinite(out.x) && std::isfinite(out.y) && std::isfinite(out.z);
}

static void hook_Player_OnUpdate(void *instance, float game_time, float delta_time, const void *method) {
    if (orig_Player_OnUpdate) {
        orig_Player_OnUpdate(instance, game_time, delta_time, method);
    }
    if (!instance) return;

    const int64_t now = now_ms();

    if (fn_Player_IsLocalPlayer(instance, nullptr) != 0) {
        if (fn_Player_get_CurHP(instance, nullptr) > 0 &&
            fn_Player_get_IsDieing(instance, nullptr) == 0) {
            g_local_player = instance;
            g_local_last_seen_ms = now;
        } else {
            g_local_player = nullptr;
        }

        if (now - g_last_log_ms >= LOG_INTERVAL_MS) {
            if (g_has_best) {
                LOGI("[Nearest] dist=%.1fm | Cam=(%.1f, %.1f, %.1f) | Head=(%.1f, %.1f, %.1f)",
                     g_best_dist,
                     g_best_cam.x, g_best_cam.y, g_best_cam.z,
                     g_best_head.x, g_best_head.y, g_best_head.z);
                g_has_best = false;
                g_best_dist = MAX_SCAN_DISTANCE;
            }
            g_last_log_ms = now;
        }
        return;
    }

    // Tu huy con tro neu qua 300ms khong thay localPlayer (tranh vang game khi ve sanh)
    if (!g_local_player || (now - g_local_last_seen_ms > LOCAL_TTL_MS)) {
        g_local_player = nullptr;
        g_has_best = false;
        g_best_dist = MAX_SCAN_DISTANCE;
        return;
    }

    if (fn_Player_IsLocalTeammate(instance, 0, nullptr) != 0) return;
    if (fn_Player_get_CurHP(instance, nullptr) <= 0 ||
        fn_Player_get_IsDieing(instance, nullptr) != 0) {
        return;
    }

    void *cam_tf = fn_Player_GetRuntimeMainCamTF(g_local_player, nullptr);
    void *head_tf = fn_Player_get_HeadBoneTF(instance, nullptr);

    Vector3 cam_pos{}, head_pos{};
    if (!read_pos(cam_tf, cam_pos) || !read_pos(head_tf, head_pos)) return;

    const float dx = head_pos.x - cam_pos.x;
    const float dy = head_pos.y - cam_pos.y;
    const float dz = head_pos.z - cam_pos.z;
    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);

    if (dist > 0.5f && dist < g_best_dist) {
        g_best_dist = dist;
        g_best_cam = cam_pos;
        g_best_head = head_pos;
        g_has_best = true;
    }
}

static uintptr_t find_il2cpp_base_ready() {
    std::ifstream maps("/proc/self/maps");
    if (!maps.is_open()) return 0;

    uintptr_t base = 0;
    bool has_exec = false;
    std::string line;

    while (std::getline(maps, line)) {
        if (line.find("libil2cpp.so") == std::string::npos) continue;

        if (base == 0) {
            auto dash = line.find('-');
            if (dash != std::string::npos) {
                base = std::stoull(line.substr(0, dash), nullptr, 16);
            }
        }
        if (line.find("r-xp") != std::string::npos) {
            has_exec = true;
        }
    }
    return has_exec ? base : 0;
}

static void hack_thread() {
    LOGI("[+] Chặng 4.2 khoi dong trong %s, cho libil2cpp.so...", TARGET_PACKAGE);

    uintptr_t base = 0;
    for (int i = 0; i < 120; ++i) {
        base = find_il2cpp_base_ready();
        if (base != 0) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }

    if (base == 0) {
        LOGI("[-] Het thoi gian cho, khong tim thay libil2cpp.so");
        return;
    }

    LOGI("[+] Tim thay libil2cpp.so tai: 0x%lx (cho 5s de game khoi tao xong...)",
         static_cast<unsigned long>(base));
    std::this_thread::sleep_for(std::chrono::seconds(5));

    fn_Player_IsLocalPlayer       = reinterpret_cast<FnPlayerIsLocal>(base + RVA_PLAYER_IS_LOCAL_PLAYER);
    fn_Player_IsLocalTeammate     = reinterpret_cast<FnPlayerIsTeammate>(base + RVA_PLAYER_IS_LOCAL_TEAMMATE);
    fn_Player_get_CurHP           = reinterpret_cast<FnPlayerGetCurHP>(base + RVA_PLAYER_GET_CUR_HP);
    fn_Player_get_IsDieing        = reinterpret_cast<FnPlayerGetIsDieing>(base + RVA_PLAYER_GET_IS_DIEING);
    fn_Player_get_HeadBoneTF      = reinterpret_cast<FnPlayerGetTransform>(base + RVA_PLAYER_GET_HEAD_BONE_TF);
    fn_Player_GetRuntimeMainCamTF = reinterpret_cast<FnPlayerGetTransform>(base + RVA_PLAYER_GET_MAIN_CAM_TF);
    fn_Transform_get_pos_Injected = reinterpret_cast<FnTransformGetPosInj>(base + RVA_TRANSFORM_GET_POS_INJ);

    void *target = reinterpret_cast<void *>(base + RVA_PLAYER_ONUPDATE);
    int ret = DobbyHook(
        target,
        reinterpret_cast<void *>(hook_Player_OnUpdate),
        reinterpret_cast<void **>(&orig_Player_OnUpdate)
    );

    LOGI("[+] DobbyHook Player.OnUpdate @ %p -> ret=%d (orig=%p)",
         target, ret, reinterpret_cast<void *>(orig_Player_OnUpdate));
}

class FFModModule : public zygisk::ModuleBase {
public:
    void onLoad(zygisk::Api *api, JNIEnv *env) override {
        this->api = api;
        this->env = env;
    }

    void preAppSpecialize(zygisk::AppSpecializeArgs *args) override {
        if (!args || !args->nice_name) {
            api->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        const char *process = env->GetStringUTFChars(args->nice_name, nullptr);
        if (process && std::strcmp(process, TARGET_PACKAGE) == 0) {
            enable_mod = true;
        } else {
            api->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY);
        }

        if (process) {
            env->ReleaseStringUTFChars(args->nice_name, process);
        }
    }

    void postAppSpecialize(const zygisk::AppSpecializeArgs *args) override {
        if (enable_mod) {
            std::thread(hack_thread).detach();
        }
    }

    void preServerSpecialize(zygisk::ServerSpecializeArgs *args) override {
        api->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY);
    }

private:
    zygisk::Api *api = nullptr;
    JNIEnv *env = nullptr;
    bool enable_mod = false;
};

REGISTER_ZYGISK_MODULE(FFModModule)
