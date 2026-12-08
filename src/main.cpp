#include <jni.h>
#include <android/log.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>

#include "zygisk.hpp"
#include "And64InlineHook.hpp"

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
static constexpr uintptr_t RVA_PLAYER_SET_AIM_ROTATION   = 0x6f2c794;
static constexpr uintptr_t RVA_TRANSFORM_GET_POS_INJ     = 0x9fe5ac4;
static constexpr uintptr_t RVA_TRANSFORM_GET_ROT_INJ     = 0x9fe60d8;

// === THONG SO KEO TAM CHANG 4.3 ===
static constexpr bool    ENABLE_AIM       = true;
static constexpr float   MIN_AIM_DISTANCE = 0.8f;   // Tranh quay loan khi dung sat lung
static constexpr float   MAX_AIM_DISTANCE = 80.0f;  // Pham vi toi da (met)
static constexpr float   MAX_FOV_DEG      = 25.0f;  // Chi khoa dich trong goc 25 do truoc tam
static constexpr int64_t LOCAL_TTL_MS     = 300;
static constexpr int64_t TARGET_TTL_MS    = 120;
static constexpr int64_t LOG_INTERVAL_MS  = 1000;

struct Vector3 {
    float x;
    float y;
    float z;
};

struct Quaternion {
    float x;
    float y;
    float z;
    float w;
};

using FnPlayerOnUpdate     = void (*)(void *, float, float, const void *);
using FnPlayerIsLocal      = uint8_t (*)(void *, const void *);
using FnPlayerIsTeammate   = uint8_t (*)(void *, uint8_t, const void *);
using FnPlayerGetCurHP     = int32_t (*)(void *, const void *);
using FnPlayerGetIsDieing  = uint8_t (*)(void *, const void *);
using FnPlayerGetTransform = void *(*)(void *, const void *);
using FnPlayerSetAimRot    = void (*)(void *, Quaternion, uint8_t, const void *);
using FnTransformGetPosInj = void (*)(void *, Vector3 *, const void *);
using FnTransformGetRotInj = void (*)(void *, Quaternion *, const void *);

static FnPlayerOnUpdate     orig_Player_OnUpdate          = nullptr;
static FnPlayerIsLocal      fn_Player_IsLocalPlayer       = nullptr;
static FnPlayerIsTeammate   fn_Player_IsLocalTeammate     = nullptr;
static FnPlayerGetCurHP     fn_Player_get_CurHP           = nullptr;
static FnPlayerGetIsDieing  fn_Player_get_IsDieing        = nullptr;
static FnPlayerGetTransform fn_Player_get_HeadBoneTF      = nullptr;
static FnPlayerGetTransform fn_Player_GetRuntimeMainCamTF = nullptr;
static FnPlayerSetAimRot    fn_Player_SetAimRotation      = nullptr;
static FnTransformGetPosInj fn_Transform_get_pos_Injected = nullptr;
static FnTransformGetRotInj fn_Transform_get_rot_Injected = nullptr;

// Bo dem an toan (khong luu va truy cap cheo con tro localPlayer)
static float   g_min_fov_dot    = 0.9063f;
static bool    g_cam_valid      = false;
static int64_t g_cam_seen_ms    = 0;
static Vector3 g_cam_pos        = {0.0f, 0.0f, 0.0f};
static Vector3 g_cam_fwd        = {0.0f, 0.0f, 1.0f};

static bool    g_has_target     = false;
static void   *g_target_ptr     = nullptr; // Chi dung de so sanh dia chi, khong dereference
static int64_t g_target_seen_ms = 0;
static float   g_target_dot     = -1.0f;
static float   g_target_dist    = MAX_AIM_DISTANCE;
static Vector3 g_target_dir     = {0.0f, 0.0f, 1.0f};

static int64_t g_last_log_ms    = 0;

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

static bool read_rot(void *tf, Quaternion &out) {
    if (!tf || !fn_Transform_get_rot_Injected) return false;
    out = {0.0f, 0.0f, 0.0f, 1.0f};
    fn_Transform_get_rot_Injected(tf, &out, nullptr);
    return std::isfinite(out.x) && std::isfinite(out.y) &&
           std::isfinite(out.z) && std::isfinite(out.w);
}

static Vector3 quat_forward(const Quaternion &q) {
    Vector3 f{};
    f.x = 2.0f * (q.x * q.z + q.w * q.y);
    f.y = 2.0f * (q.y * q.z - q.w * q.x);
    f.z = 1.0f - 2.0f * (q.x * q.x + q.y * q.y);

    const float len = std::sqrt(f.x * f.x + f.y * f.y + f.z * f.z);
    if (len > 1e-5f) {
        f.x /= len;
        f.y /= len;
        f.z /= len;
    }
    return f;
}

static Quaternion dir_to_unity_quaternion(float dx, float dy, float dz) {
    const float len = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (len < 1e-5f) return {0.0f, 0.0f, 0.0f, 1.0f};

    const float fx = dx / len;
    const float fy = std::clamp(dy / len, -1.0f, 1.0f);
    const float fz = dz / len;

    const float yaw = std::atan2(fx, fz);
    const float pitch = -std::asin(fy);

    const float cy = std::cos(yaw * 0.5f);
    const float sy = std::sin(yaw * 0.5f);
    const float cp = std::cos(pitch * 0.5f);
    const float sp = std::sin(pitch * 0.5f);

    return {cy * sp, sy * cp, -sy * sp, cy * cp};
}

static void clear_target() {
    g_has_target = false;
    g_target_ptr = nullptr;
    g_target_dot = -1.0f;
    g_target_dist = MAX_AIM_DISTANCE;
}

static void hook_Player_OnUpdate(void *instance, float game_time, float delta_time, const void *method) {
    if (orig_Player_OnUpdate) {
        orig_Player_OnUpdate(instance, game_time, delta_time, method);
    }
    if (!instance) return;

    const int64_t now = now_ms();

    if (fn_Player_IsLocalPlayer(instance, nullptr) != 0) {
        if (fn_Player_get_CurHP(instance, nullptr) <= 0 ||
            fn_Player_get_IsDieing(instance, nullptr) != 0) {
            g_cam_valid = false;
            clear_target();
            return;
        }

        void *cam_tf = fn_Player_GetRuntimeMainCamTF(instance, nullptr);
        Vector3 cam_pos{};
        Quaternion cam_rot{};
        if (read_pos(cam_tf, cam_pos) && read_rot(cam_tf, cam_rot)) {
            g_cam_pos = cam_pos;
            g_cam_fwd = quat_forward(cam_rot);
            g_cam_valid = true;
            g_cam_seen_ms = now;
        } else {
            g_cam_valid = false;
            clear_target();
            return;
        }

        if (g_has_target) {
            if (now - g_target_seen_ms > TARGET_TTL_MS) {
                clear_target();
            } else if (ENABLE_AIM && fn_Player_SetAimRotation) {
                Quaternion aim_q = dir_to_unity_quaternion(
                    g_target_dir.x, g_target_dir.y, g_target_dir.z
                );
                fn_Player_SetAimRotation(instance, aim_q, 0, nullptr);

                if (now - g_last_log_ms >= LOG_INTERVAL_MS) {
                    const float fov_deg = std::acos(std::clamp(g_target_dot, -1.0f, 1.0f)) * 57.2957795f;
                    LOGI("[Lock] dist=%.1fm | fov=%.1f deg", g_target_dist, fov_deg);
                    g_last_log_ms = now;
                }
            }
        }
        return;
    }

    // Khong quet dich neu camera da qua han (chuyen canh / ket thuc tran)
    if (!g_cam_valid || (now - g_cam_seen_ms > LOCAL_TTL_MS)) {
        g_cam_valid = false;
        clear_target();
        return;
    }

    const bool is_valid_enemy =
        (fn_Player_IsLocalTeammate(instance, 0, nullptr) == 0) &&
        (fn_Player_get_CurHP(instance, nullptr) > 0) &&
        (fn_Player_get_IsDieing(instance, nullptr) == 0);

    if (!is_valid_enemy) {
        if (instance == g_target_ptr) clear_target();
        return;
    }

    void *head_tf = fn_Player_get_HeadBoneTF(instance, nullptr);
    Vector3 head_pos{};
    if (!read_pos(head_tf, head_pos)) {
        if (instance == g_target_ptr) clear_target();
        return;
    }

    const float dx = head_pos.x - g_cam_pos.x;
    const float dy = head_pos.y - g_cam_pos.y;
    const float dz = head_pos.z - g_cam_pos.z;
    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);

    if (dist < MIN_AIM_DISTANCE || dist > MAX_AIM_DISTANCE) {
        if (instance == g_target_ptr) clear_target();
        return;
    }

    const float inv_dist = 1.0f / dist;
    const float dot = (dx * inv_dist) * g_cam_fwd.x +
                      (dy * inv_dist) * g_cam_fwd.y +
                      (dz * inv_dist) * g_cam_fwd.z;

    if (dot < g_min_fov_dot) {
        if (instance == g_target_ptr) clear_target();
        return;
    }

    if (!g_has_target || instance == g_target_ptr || dot > g_target_dot) {
        g_has_target = true;
        g_target_ptr = instance;
        g_target_seen_ms = now;
        g_target_dot = dot;
        g_target_dist = dist;
        g_target_dir = {dx, dy, dz};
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
    g_min_fov_dot = std::cos(MAX_FOV_DEG * 3.14159265f / 180.0f);
    LOGI("[+] Chang 4.3 khoi dong trong %s (FOV=%.0f deg, max=%.0fm)",
         TARGET_PACKAGE, MAX_FOV_DEG, MAX_AIM_DISTANCE);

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
    fn_Player_SetAimRotation      = reinterpret_cast<FnPlayerSetAimRot>(base + RVA_PLAYER_SET_AIM_ROTATION);
    fn_Transform_get_pos_Injected = reinterpret_cast<FnTransformGetPosInj>(base + RVA_TRANSFORM_GET_POS_INJ);
    fn_Transform_get_rot_Injected = reinterpret_cast<FnTransformGetRotInj>(base + RVA_TRANSFORM_GET_ROT_INJ);

    void *target = reinterpret_cast<void *>(base + RVA_PLAYER_ONUPDATE);
    A64HookFunction(
        target,
        reinterpret_cast<void *>(hook_Player_OnUpdate),
        reinterpret_cast<void **>(&orig_Player_OnUpdate)
    );

    LOGI("[+] A64HookFunction Player.OnUpdate @ %p -> orig=%p",
         target, reinterpret_cast<void *>(orig_Player_OnUpdate));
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
