#include <jni.h>
#include <android/log.h>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <chrono>

#include "zygisk.hpp"

#define LOG_TAG "FFMod"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

static constexpr const char *TARGET_PACKAGE = "com.dts.freefireth";
static constexpr uintptr_t RVA_PLAYER_ONUPDATE = 0x6f4f9b0;

static uintptr_t find_module_base(const char *module_name) {
    std::ifstream maps("/proc/self/maps");
    if (!maps.is_open()) return 0;

    std::string line;
    while (std::getline(maps, line)) {
        if (line.find(module_name) != std::string::npos) {
            auto dash = line.find('-');
            if (dash != std::string::npos) {
                return std::stoull(line.substr(0, dash), nullptr, 16);
            }
        }
    }
    return 0;
}

static void hack_thread() {
    LOGI("[+] Da vao luong nen trong %s, dang cho libil2cpp.so...", TARGET_PACKAGE);

    uintptr_t il2cpp_base = 0;
    for (int i = 0; i < 120; ++i) { // Cho toi da 60 giay
        il2cpp_base = find_module_base("libil2cpp.so");
        if (il2cpp_base != 0) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }

    if (il2cpp_base == 0) {
        LOGI("[-] Het thoi gian cho, khong tim thay libil2cpp.so");
        return;
    }

    LOGI("[+] Tim thay libil2cpp.so tai: 0x%lx", static_cast<unsigned long>(il2cpp_base));
    LOGI("[+] Dia chi du kien Player.OnUpdate: 0x%lx",
         static_cast<unsigned long>(il2cpp_base + RVA_PLAYER_ONUPDATE));
}

class FFModModule : public zygisk::ModuleBase {
public:
    void onLoad(zygisk::Api *api, JNIEnv *env) override {
        this->api = api;
        this->env = env;
    }

    void preAppSpecialize(zygisk::AppSpecializeArgs *args) override {
        if (!args || !args->nice_name || !*args->nice_name) {
            api->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        const char *process = env->GetStringUTFChars(*args->nice_name, nullptr);
        if (process && std::strcmp(process, TARGET_PACKAGE) == 0) {
            enable_mod = true;
        } else {
            // Tu dong go thu vien o moi ung dung khac de khong anh huong he thong
            api->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY);
        }

        if (process) {
            env->ReleaseStringUTFChars(*args->nice_name, process);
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
