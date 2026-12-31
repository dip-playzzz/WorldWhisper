#include "Runtime.hpp"
#include "Diag.hpp"
#include "GameHooks.hpp"
#include "config/ConfigManager.hpp"
#include "launcher/ModuleMenu.hpp"
#include "modules/ModuleRegistry.hpp"
#include "core/memory/Hooks.hpp"
#include <bedrocktools/events/EventBus.hpp>
#include <bedrocktools/Version.hpp>
#include <bedrocktools/memory/Signatures.hpp>
#include <pl/Input.hpp>
#include <atomic>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <mutex>
#include <unistd.h>

namespace bedrocktools::core {
namespace {
std::atomic_bool enabled = false;
std::atomic_bool resolved = false;
std::atomic_bool installed = false;
std::mutex resolveMutex;
std::mutex installMutex;
thread_local bool resolvingFromDlopen = false;
void* (*dlopenOriginal)(const char*, int) = nullptr;
bedrocktools::hooks::Handle dlopenHook = nullptr;
bool eventsWired = false;
int containerDepth = 0;
int chatDepth = 0;

class ResolveGuard {
public:
    ResolveGuard() : mPrevious(resolvingFromDlopen) { resolvingFromDlopen = true; }
    ~ResolveGuard() { resolvingFromDlopen = mPrevious; }
private:
    bool mPrevious;
};

void* dlopenDetour(const char* filename, int flags) {
    void* handle = dlopenOriginal ? dlopenOriginal(filename, flags) : nullptr;
    if (handle && filename && !(flags & RTLD_NOLOAD) && !resolvingFromDlopen
        && std::strstr(filename, "libminecraftpe.so")) {
        Runtime::get().minecraftLoaded();
    }
    return handle;
}
}

Runtime& Runtime::get() {
    static Runtime runtime;
    return runtime;
}

const std::filesystem::path& Runtime::resourceDirectory() const noexcept {
    return mResourceDirectory;
}

const std::string& Runtime::modId() const noexcept {
    return mModId;
}

bool Runtime::launcherContext() const {
    int fd = open("/proc/self/cmdline", O_RDONLY);
    if (fd < 0) return false;
    char command[256]{};
    const auto size = read(fd, command, sizeof(command) - 1);
    close(fd);
    if (size <= 0) return false;
    // Accept the launcher itself, its ":minecraft" process, forks/variants under org.levimc.*,
    // and the stock game package. Anything else is a helper process and stays idle.
    return std::strncmp(command, "org.levimc.", 11) == 0
        || std::strcmp(command, "com.mojang.minecraftpe") == 0;
}

bool Runtime::resolveSignatures() {
    std::lock_guard lock(resolveMutex);
    if (resolved.load(std::memory_order_acquire)) return true;
    ResolveGuard guard;
    worldwhisper::diag::log("scanning libminecraftpe.so for signatures...");
    const bool ok = bedrocktools::memory::resolveAll("libminecraftpe.so");
    resolved.store(ok, std::memory_order_release);
    worldwhisper::diag::log("signature scan: %s", ok ? "at least one signature matched" : "NOTHING matched (game version not supported by this build)");
    return ok;
}

void Runtime::wireEvents() {
    if (eventsWired) return;
    eventsWired = true;
    using namespace bedrocktools::events;
    bus().subscribe<FrameEvent>([](auto&) {
        ModuleRegistry::get().onFrame();
    });
    bus().subscribe<MouseInputEvent>([](auto& event) {
        if (ModuleRegistry::get().onMouseEvent(event.button, event.down)) event.cancel();
    });
    bus().subscribe<ScreenStateEvent>([](auto& event) {
        int& depth = event.screen == ScreenKind::Container ? containerDepth : chatDepth;
        if (event.phase == ScreenPhase::Opened) ++depth;
        else if (depth > 0) --depth;
        ModuleRegistry::get().setKeybindBlocked(containerDepth > 0 || chatDepth > 0);
    });
    pl::input::registerMouseCallback([](const pl::input::MouseEvent& input) {
        MouseInputEvent event{input.button, input.isDown};
        bus().publish(event);
        return event.cancelled();
    });
}

bool Runtime::install() {
    std::lock_guard lock(installMutex);
    if (installed.load(std::memory_order_acquire)) return true;
    worldwhisper::diag::log("install: start");
    if (!resolved.load(std::memory_order_acquire) && !resolveSignatures()) {
        worldwhisper::diag::log("install: ABORTED, signatures could not be resolved. No menu will appear. This usually means the game version is not supported.");
        return false;
    }
    if (!gamehooks::install()) {
        worldwhisper::diag::log("install: ABORTED, a required game hook failed (see the lines above). No menu will appear.");
        return false;
    }
    registerAllModules();
    worldwhisper::diag::log("install: %zu module(s) registered", ModuleRegistry::get().modules().size());
    wireEvents();
    ModuleRegistry::get().initialize();
    worldwhisper::diag::log("install: modules initialized");
    bedrocktools::config::ConfigManager::get().load();
    worldwhisper::diag::log("install: config loaded");
    registerModulesWithLauncher();
    worldwhisper::diag::log("install: menu registration finished, startup complete");
    installed.store(true, std::memory_order_release);
    return true;
}

void Runtime::minecraftLoaded() {
    worldwhisper::diag::log("libminecraftpe.so finished loading");
    if (!resolveSignatures()) return;
    if (enabled.load(std::memory_order_acquire)) install();
}

bool Runtime::load(pl::mod::ModContext& context) {
    mModId = context.id();
    worldwhisper::diag::init(context.configDir());
    char cmdline[128]{};
    if (int fd = open("/proc/self/cmdline", O_RDONLY); fd >= 0) {
        read(fd, cmdline, sizeof(cmdline) - 1);
        close(fd);
    }
    worldwhisper::diag::log("%s v%s by %s loading (mod id '%s')", std::string(bedrocktools::Name).c_str(),
        std::string(bedrocktools::Version).c_str(), std::string(bedrocktools::Author).c_str(), mModId.c_str());
    worldwhisper::diag::log("process: '%s', launcher context: %s", cmdline, launcherContext() ? "yes" : "NO (mod will stay idle)");
    worldwhisper::diag::log("config dir: %s", context.configDir().string().c_str());
    mResourceDirectory = context.resourceDir();
    mDataDirectory = context.configDir().parent_path() / "data";
    bedrocktools::config::ConfigManager::get().setConfigPath((context.configDir() / "config.json").string());
    if (!launcherContext()) return true;
    void* minecraft = dlopen("libminecraftpe.so", RTLD_NOW | RTLD_NOLOAD);
    worldwhisper::diag::log("libminecraftpe.so already loaded at mod load: %s", minecraft ? "yes" : "no (will wait for it)");
    if (minecraft) {
        resolveSignatures();
        dlclose(minecraft);
        return true;
    }
    bedrocktools::hooks::LibraryHandle libdl = bedrocktools::hooks::openLibrary("libdl.so");
    if (!libdl) return true;
    void* symbol = reinterpret_cast<void*>(bedrocktools::hooks::symbol(libdl, "dlopen"));
    if (symbol) dlopenHook = bedrocktools::hooks::install(symbol, reinterpret_cast<void*>(dlopenDetour), reinterpret_cast<void**>(&dlopenOriginal));
    worldwhisper::diag::log("dlopen watcher (waits for the game library): %s", dlopenHook ? "installed" : "FAILED, startup may never trigger");
    bedrocktools::hooks::closeLibrary(libdl);
    return true;
}

bool Runtime::enable(pl::mod::ModContext&) {
    worldwhisper::diag::log("enable() called by the launcher");
    enabled.store(true, std::memory_order_release);
    if (!launcherContext()) {
        worldwhisper::diag::log("enable(): not a launcher process, staying idle");
        return true;
    }
    if (!resolved.load(std::memory_order_acquire)) {
        void* minecraft = dlopen("libminecraftpe.so", RTLD_NOW | RTLD_NOLOAD);
        if (!minecraft) {
            worldwhisper::diag::log("enable(): game library not loaded yet, waiting for it");
            return true;
        }
        resolveSignatures();
        dlclose(minecraft);
    }
    install();
    return true;
}

bool Runtime::disable(pl::mod::ModContext&) {
    worldwhisper::diag::log("disable() called by the launcher");
    enabled.store(false, std::memory_order_release);
    bedrocktools::config::ConfigManager::get().flush();
    return true;
}

bool Runtime::unload(pl::mod::ModContext&) {
    worldwhisper::diag::log("unload() called by the launcher");
    enabled.store(false, std::memory_order_release);
    bedrocktools::config::ConfigManager::get().flush();
    return true;
}

}
