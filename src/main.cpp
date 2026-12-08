#include <jni.h>
#include <android/log.h>
#include <algorithm>
#include <atomic>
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
static constexpr const char *CONFIG_PATH    = "/sdcard/Android/data/com.dts.freefireth/files/ffmod.cfg";

// === BO RVA MAC DINH (CO THE GHI DE TRONG ffmod.cfg KHI GAME CAP NHAT OB MOI) ===
struct Offsets {
    uintptr_t player_on_update      = 0x6f4f9b0;
    uintptr_t player_is_local       = 0x6ef7208;
    uintptr_t player_is_teammate    = 0x6f4720c;
    uintptr_t player_get_cur_hp     = 0x6f92d84;
    uintptr_t player_get_is_dieing  = 0x6f157c0;
    uintptr_t player_get_head_tf    = 0x6f2f4b8;
    uintptr_t player_get_cam_tf     = 0x6f26c3c;
    uintptr_t player_get_aim_rot    = 0x6f1c280;
    uintptr_t player_set_aim_rot    = 0x6f2c794;
    uintptr_t player_is_firing      = 0x6f18750;
    uintptr_t player_is_sighting    = 0x6f2101c;
    uintptr_t tf_get_pos_injected   = 0x9fe5ac4;
    uintptr_t tf_get_rot_injected   = 0x9fe60d8;
};

static Offsets g_off{};

// === THONG SO CHINH NONG (TU CAP NHAT MOI 2 GIAY TU ffmod.cfg) ===
static std::atomic<bool>  g_cfg_enable{true};
static std::atomic<int>   g_cfg_trigger_mode{3};      // 0=luon bat, 1=ban, 2=ngam, 3=ban hoac ngam
static std::atomic<float> g_cfg_fov_deg{25.0f};
static std::atomic<float> g_cfg_min_fov_dot{0.9063f};
static std::atomic<float> g_cfg_min_dist{0.8f};
static std::atomic<float> g_cfg_max_dist{80.0f};
static std::atomic<float> g_cfg_smooth{0.35f};
static std::atomic<float> g_cfg_head_y_offset{0.0f};

static constexpr int64_t LOCAL_TTL_MS    = 300;
static constexpr int64_t TARGET_TTL_MS   = 120;
static constexpr int64_t LOG_INTERVAL_MS = 1500;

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
using FnPlayerGetBool      = uint8_t (*)(void *, const void *);
using FnPlayerIsTeammate   = uint8_t (*)(void *, uint8_t, const void *);
using FnPlayerGetCurHP     = int32_t (*)(void *, const void *);
using FnPlayerGetTransform = void *(*)(void *, const void *);
using FnPlayerGetAimRot    = Quaternion (*)(void *, const void *);
using FnPlayerSetAimRot    = void (*)(void *, Quaternion, uint8_t, const void *);
using FnTransformGetPosInj = void (*)(void *, Vector3 *, const void *);
using FnTransformGetRotInj = void (*)(void *, Quaternion *, const void *);

static FnPlayerOnUpdate     orig_Player_OnUpdate          = nullptr;
static FnPlayerGetBool      fn_Player_IsLocalPlayer       = nullptr;
static FnPlayerIsTeammate   fn_Player_IsLocalTeammate     = nullptr;
static FnPlayerGetCurHP     fn_Player_get_CurHP           = nullptr;
static FnPlayerGetBool      fn_Player_get_IsDieing        = nullptr;
static FnPlayerGetTransform fn_Player_get_HeadBoneTF      = nullptr;
static FnPlayerGetTransform fn_Player_GetRuntimeMainCamTF = nullptr;
static FnPlayerGetAimRot    fn_Player_GetAimRotation      = nullptr;
static FnPlayerSetAimRot    fn_Player_SetAimRotation      = nullptr;
static FnPlayerGetBool      fn_Player_IsFiring            = nullptr;
static FnPlayerGetBool      fn_Player_get_IsSighting      = nullptr;
static FnTransformGetPosInj fn_Transform_get_pos_Injected = nullptr;
static FnTransformGetRotInj fn_Transform_get_rot_Injected = nullptr;

// Trang thai an toan tren Main Thread
static bool       g_cam_valid      = false;
static int64_t    g_cam_seen_ms    = 0;
static Vector3    g_cam_pos        = {0.0f, 0.0f, 0.0f};
static Vector3    g_cam_fwd        = {0.0f, 0.0f, 1.0f};
static Quaternion g_cam_rot        = {0.0f, 0.0f, 0.0f, 1.0f};

static bool    g_has_target     = false;
static void   *g_target_ptr     = nullptr;
static int64_t g_target_seen_ms = 0;
static float   g_target_dot     = -1.0f;
static float   g_target_dist    = 80.0f;
static Vector3 g_target_dir     = {0.0f, 0.0f, 1.0f};
static int64_t g_last_log_ms    = 0;

static bool    g_prev_firing    = false;
static bool    g_prev_sighting  = false;

static int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

static bool quat_valid(const Quaternion &q) {
    if (!std::isfinite(q.x) || !std::isfinite(q.y) ||
        !std::isfinite(q.z) || !std::isfinite(q.w)) {
        return false;
    }
    const float n2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    return n2 > 0.25f && n2 < 4.0f;
}

static Quaternion quat_normalize(Quaternion q) {
    const float len = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (len > 1e-5f) {
        q.x /= len;
        q.y /= len;
        q.z /= len;
        q.w /= len;
    } else {
        q = {0.0f, 0.0f, 0.0f, 1.0f};
    }
    return q;
}

static Quaternion quat_slerp(Quaternion a, Quaternion b, float t) {
    t = std::clamp(t, 0.01f, 1.0f);
    if (t >= 0.99f) return quat_normalize(b);

    a = quat_normalize(a);
    b = quat_normalize(b);

    float dot = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    if (dot < 0.0f) {
        b.x = -b.x;
        b.y = -b.y;
        b.z = -b.z;
        b.w = -b.w;
        dot = -dot;
    }

    if (dot > 0.9995f) {
        return quat_normalize({
            a.x + t * (b.x - a.x),
            a.y + t * (b.y - a.y),
            a.z + t * (b.z - a.z),
            a.w + t * (b.w - a.w)
        });
    }

    const float theta_0 = std::acos(std::clamp(dot, -1.0f, 1.0f));
    const float theta = theta_0 * t;
    const float sin_theta = std::sin(theta);
    const float sin_theta_0 = std::sin(theta_0);
    const float s0 = std::cos(theta) - dot * sin_theta / sin_theta_0;
    const float s1 = sin_theta / sin_theta_0;

    return quat_normalize({
        s0 * a.x + s1 * b.x,
        s0 * a.y + s1 * b.y,
        s0 * a.z + s1 * b.z,
        s0 * a.w + s1 * b.w
    });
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
    return quat_valid(out);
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

static std::string trim_str(std::string s) {
    auto not_space = [](unsigned char ch) { return ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n'; };
    auto b = std::find_if(s.begin(), s.end(), not_space);
    auto e = std::find_if(s.rbegin(), s.rend(), not_space).base();
    if (b >= e) return "";
    return std::string(b, e);
}

static void write_default_config_if_missing() {
    std::ifstream check(CONFIG_PATH);
    if (check.good()) return;

    std::ofstream out(CONFIG_PATH);
    if (!out.is_open()) return;

    out << "# Cau hinh nong (tu nap lai moi 2 giay, khong can khoi dong lai)\n"
        << "enable=1\n"
        << "trigger_mode=3\n"
        << "# trigger_mode: 0=luon bat, 1=chi khi ban, 2=chi khi ngam, 3=ban hoac ngam\n"
        << "fov=25.0\n"
        << "min_dist=0.8\n"
        << "max_dist=80.0\n"
        << "smooth=0.35\n"
        << "head_y_offset=0.0\n"
        << "\n"
        << "# Bo RVA arm64-v8a (chi doc 1 lan luc mo game; doi o day khi game ra OB moi)\n"
        << "rva_on_update=0x6f4f9b0\n"
        << "rva_is_local=0x6ef7208\n"
        << "rva_is_teammate=0x6f4720c\n"
        << "rva_get_hp=0x6f92d84\n"
        << "rva_get_dieing=0x6f157c0\n"
        << "rva_get_head_tf=0x6f2f4b8\n"
        << "rva_get_cam_tf=0x6f26c3c\n"
        << "rva_get_aim_rot=0x6f1c280\n"
        << "rva_set_aim_rot=0x6f2c794\n"
        << "rva_is_firing=0x6f18750\n"
        << "rva_is_sighting=0x6f2101c\n"
        << "rva_tf_get_pos=0x9fe5ac4\n"
        << "rva_tf_get_rot=0x9fe60d8\n";
}

static void load_config(bool load_offsets) {
    std::ifstream in(CONFIG_PATH);
    if (!in.is_open()) return;

    std::string line;
    while (std::getline(in, line)) {
        auto hash = line.find('#');
        if (hash != std::string::npos) line = line.substr(0, hash);

        auto eq = line.find('=');
        if (eq == std::string::npos) continue;

        const std::string key = trim_str(line.substr(0, eq));
        const std::string val = trim_str(line.substr(eq + 1));
        if (key.empty() || val.empty()) continue;

        try {
            if (key == "enable") {
                g_cfg_enable.store(std::stoi(val) != 0, std::memory_order_relaxed);
            } else if (key == "trigger_mode") {
                g_cfg_trigger_mode.store(std::clamp(std::stoi(val), 0, 3), std::memory_order_relaxed);
            } else if (key == "fov") {
                float fov = std::clamp(std::stof(val), 1.0f, 180.0f);
                g_cfg_fov_deg.store(fov, std::memory_order_relaxed);
                g_cfg_min_fov_dot.store(std::cos(fov * 3.14159265f / 180.0f), std::memory_order_relaxed);
            } else if (key == "min_dist") {
                g_cfg_min_dist.store(std::clamp(std::stof(val), 0.1f, 50.0f), std::memory_order_relaxed);
            } else if (key == "max_dist") {
                g_cfg_max_dist.store(std::clamp(std::stof(val), 5.0f, 300.0f), std::memory_order_relaxed);
            } else if (key == "smooth") {
                g_cfg_smooth.store(std::clamp(std::stof(val), 0.05f, 1.0f), std::memory_order_relaxed);
            } else if (key == "head_y_offset") {
                g_cfg_head_y_offset.store(std::clamp(std::stof(val), -0.5f, 0.5f), std::memory_order_relaxed);
            } else if (load_offsets) {
                uintptr_t hex_v = static_cast<uintptr_t>(std::stoull(val, nullptr, 0));
                if (hex_v == 0) continue;
                if (key == "rva_on_update")        g_off.player_on_update = hex_v;
                else if (key == "rva_is_local")    g_off.player_is_local = hex_v;
                else if (key == "rva_is_teammate") g_off.player_is_teammate = hex_v;
                else if (key == "rva_get_hp")      g_off.player_get_cur_hp = hex_v;
                else if (key == "rva_get_dieing")  g_off.player_get_is_dieing = hex_v;
                else if (key == "rva_get_head_tf") g_off.player_get_head_tf = hex_v;
                else if (key == "rva_get_cam_tf")  g_off.player_get_cam_tf = hex_v;
                else if (key == "rva_get_aim_rot") g_off.player_get_aim_rot = hex_v;
                else if (key == "rva_set_aim_rot") g_off.player_set_aim_rot = hex_v;
                else if (key == "rva_is_firing")   g_off.player_is_firing = hex_v;
                else if (key == "rva_is_sighting") g_off.player_is_sighting = hex_v;
                else if (key == "rva_tf_get_pos")  g_off.tf_get_pos_injected = hex_v;
                else if (key == "rva_tf_get_rot")  g_off.tf_get_rot_injected = hex_v;
            }
        } catch (...) {
            // Bo qua dong sai dinh dang de tranh crash
        }
    }
}

static void clear_target() {
    g_has_target = false;
    g_target_ptr = nullptr;
    g_target_dot = -1.0f;
    g_target_dist = g_cfg_max_dist.load(std::memory_order_relaxed);
}

static void hook_Player_OnUpdate(void *instance, float game_time, float delta_time, const void *method) {
    if (orig_Player_OnUpdate) {
        orig_Player_OnUpdate(instance, game_time, delta_time, method);
    }
    if (!instance) return;

    if (!g_cfg_enable.load(std::memory_order_relaxed)) {
        g_cam_valid = false;
        clear_target();
        return;
    }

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
            g_cam_rot = cam_rot;
            g_cam_fwd = quat_forward(cam_rot);
            g_cam_valid = true;
            g_cam_seen_ms = now;
        } else {
            g_cam_valid = false;
            clear_target();
            return;
        }

        const bool is_firing   = fn_Player_IsFiring && (fn_Player_IsFiring(instance, nullptr) != 0);
        const bool is_sighting = fn_Player_get_IsSighting && (fn_Player_get_IsSighting(instance, nullptr) != 0);

        if (is_firing != g_prev_firing || is_sighting != g_prev_sighting) {
            g_prev_firing = is_firing;
            g_prev_sighting = is_sighting;
            LOGI("[State] IsFiring=%d | IsSighting=%d", is_firing ? 1 : 0, is_sighting ? 1 : 0);
        }

        const int trig = g_cfg_trigger_mode.load(std::memory_order_relaxed);
        bool trigger_active = false;
        if (trig == 0)      trigger_active = true;
        else if (trig == 1) trigger_active = is_firing;
        else if (trig == 2) trigger_active = is_sighting;
        else                trigger_active = (is_firing || is_sighting);

        if (g_has_target) {
            if (now - g_target_seen_ms > TARGET_TTL_MS) {
                clear_target();
            } else if (trigger_active && fn_Player_SetAimRotation) {
                Quaternion target_q = dir_to_unity_quaternion(
                    g_target_dir.x, g_target_dir.y, g_target_dir.z
                );

                const float smooth = g_cfg_smooth.load(std::memory_order_relaxed);
                Quaternion final_q = target_q;

                if (smooth < 0.99f) {
                    Quaternion cur_q = g_cam_rot;
                    if (fn_Player_GetAimRotation) {
                        Quaternion aim_q = fn_Player_GetAimRotation(instance, nullptr);
                        if (quat_valid(aim_q)) cur_q = aim_q;
                    }
                    final_q = quat_slerp(cur_q, target_q, smooth);
                }

                fn_Player_SetAimRotation(instance, final_q, 0, nullptr);

                if (now - g_last_log_ms >= LOG_INTERVAL_MS) {
                    const float fov_deg = std::acos(std::clamp(g_target_dot, -1.0f, 1.0f)) * 57.2957795f;
                    LOGI("[SmoothLock] dist=%.1fm | fov=%.1f | smooth=%.2f | trig=%d (F=%d S=%d)",
                         g_target_dist, fov_deg, smooth, trig, is_firing ? 1 : 0, is_sighting ? 1 : 0);
                    g_last_log_ms = now;
                }
            }
        }
        return;
    }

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

    head_pos.y += g_cfg_head_y_offset.load(std::memory_order_relaxed);

    const float dx = head_pos.x - g_cam_pos.x;
    const float dy = head_pos.y - g_cam_pos.y;
    const float dz = head_pos.z - g_cam_pos.z;
    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);

    const float min_d = g_cfg_min_dist.load(std::memory_order_relaxed);
    const float max_d = g_cfg_max_dist.load(std::memory_order_relaxed);
    if (dist < min_d || dist > max_d) {
        if (instance == g_target_ptr) clear_target();
        return;
    }

    const float inv_dist = 1.0f / dist;
    const float dot = (dx * inv_dist) * g_cam_fwd.x +
                      (dy * inv_dist) * g_cam_fwd.y +
                      (dz * inv_dist) * g_cam_fwd.z;

    if (dot < g_cfg_min_fov_dot.load(std::memory_order_relaxed)) {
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
    LOGI("[+] Chang 4.4b khoi dong trong %s", TARGET_PACKAGE);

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

    write_default_config_if_missing();
    load_config(true);

    LOGI("[+] Cau hinh ban dau: enable=%d | trig=%d | fov=%.1f | max_dist=%.1f | smooth=%.2f | y_off=%.2f",
         g_cfg_enable.load() ? 1 : 0,
         g_cfg_trigger_mode.load(),
         g_cfg_fov_deg.load(),
         g_cfg_max_dist.load(),
         g_cfg_smooth.load(),
         g_cfg_head_y_offset.load());

    fn_Player_IsLocalPlayer       = reinterpret_cast<FnPlayerGetBool>(base + g_off.player_is_local);
    fn_Player_IsLocalTeammate     = reinterpret_cast<FnPlayerIsTeammate>(base + g_off.player_is_teammate);
    fn_Player_get_CurHP           = reinterpret_cast<FnPlayerGetCurHP>(base + g_off.player_get_cur_hp);
    fn_Player_get_IsDieing        = reinterpret_cast<FnPlayerGetBool>(base + g_off.player_get_is_dieing);
    fn_Player_get_HeadBoneTF      = reinterpret_cast<FnPlayerGetTransform>(base + g_off.player_get_head_tf);
    fn_Player_GetRuntimeMainCamTF = reinterpret_cast<FnPlayerGetTransform>(base + g_off.player_get_cam_tf);
    fn_Player_GetAimRotation      = reinterpret_cast<FnPlayerGetAimRot>(base + g_off.player_get_aim_rot);
    fn_Player_SetAimRotation      = reinterpret_cast<FnPlayerSetAimRot>(base + g_off.player_set_aim_rot);
    fn_Player_IsFiring            = reinterpret_cast<FnPlayerGetBool>(base + g_off.player_is_firing);
    fn_Player_get_IsSighting      = reinterpret_cast<FnPlayerGetBool>(base + g_off.player_is_sighting);
    fn_Transform_get_pos_Injected = reinterpret_cast<FnTransformGetPosInj>(base + g_off.tf_get_pos_injected);
    fn_Transform_get_rot_Injected = reinterpret_cast<FnTransformGetRotInj>(base + g_off.tf_get_rot_injected);

    void *target = reinterpret_cast<void *>(base + g_off.player_on_update);
    A64HookFunction(
        target,
        reinterpret_cast<void *>(hook_Player_OnUpdate),
        reinterpret_cast<void **>(&orig_Player_OnUpdate)
    );

    LOGI("[+] A64HookFunction Player.OnUpdate @ %p -> orig=%p",
         target, reinterpret_cast<void *>(orig_Player_OnUpdate));

    while (true) {
        std::this_thread::sleep_for(std::chrono::seconds(2));
        load_config(false);
    }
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
