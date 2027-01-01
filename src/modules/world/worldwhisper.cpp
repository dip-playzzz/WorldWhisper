// WorldWhisper (GPL-3.0-or-later). Game reads follow BedrockTools (MIT, RadiantByte).
#include "worldwhisper.hpp"

#include "core/Diag.hpp"
#include "config/ConfigManager.hpp"
#include "core/Runtime.hpp"
#include "diary_art.hpp"
#include "modules/ModuleRegistry.hpp"
#include <bedrocktools/memory/Signatures.hpp>
#include <bedrocktools/sdk/world/Actor.hpp>
#include <bedrocktools/sdk/world/BlockSource.hpp>

#include <EGL/egl.h>
#include <dlfcn.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

namespace {
namespace diary = worldwhisper::diary;

WorldWhisperModule* gModule = nullptr;

// The launcher's package name: the process name without its ":minecraft" suffix.
std::string packageName() {
    std::ifstream input("/proc/self/cmdline");
    std::string name;
    std::getline(input, name, '\0');
    return name.substr(0, name.find(':'));
}

using bedrocktools::memory::SignatureId;
namespace offsets = bedrocktools::sdk::offsets;

long long steadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

constexpr std::size_t BiomeNameOffset = 400 + 8;  // Biome HashedString: hash, then string

// Reads game memory without crashing on a bad address.
bool safeRead(std::uintptr_t address, void* out, std::size_t size) {
    iovec local{out, size};
    iovec remote{reinterpret_cast<void*>(address), size};
    return address > 0x10000 &&
        syscall(__NR_process_vm_readv, getpid(), &local, 1UL, &remote, 1UL, 0UL) == static_cast<long>(size);
}

// Reads a libc++ std::string and accepts only something that looks like a biome id.
std::string readBiomeName(std::uintptr_t address) {
    unsigned char raw[24]{};
    if (!safeRead(address, raw, sizeof(raw))) return {};
    char buffer[65]{};
    std::size_t length = 0;
    if (raw[0] & 1) {
        std::uintptr_t data = 0;
        std::memcpy(&length, raw + 8, sizeof(length));
        std::memcpy(&data, raw + 16, sizeof(data));
        if (length == 0 || length > 64 || !safeRead(data, buffer, length)) return {};
    } else {
        length = raw[0] >> 1;
        if (length == 0 || length > 22) return {};
        std::memcpy(buffer, raw + 1, length);
    }
    for (std::size_t i = 0; i < length; ++i) {
        const char c = buffer[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == ':')) return {};
    }
    return {buffer, length};
}

std::string fileNameFor(const std::string& worldId) {
    static constexpr char hex[] = "0123456789abcdef";
    std::string name;
    for (const unsigned char c : worldId.substr(0, 64)) {
        name += hex[c >> 4];
        name += hex[c & 15];
    }
    return name + ".json";
}

const char* dimensionName(int id) {
    return id == 1 ? "Nether" : id == 2 ? "End" : "Overworld";
}

std::string shortBiome(std::string name) {
    if (const auto colon = name.find(':'); colon != std::string::npos) name.erase(0, colon + 1);
    std::replace(name.begin(), name.end(), '_', ' ');
    return name;
}

std::string place(const nlohmann::json& entry) {
    return std::to_string(entry.value("x", 0)) + " " + std::to_string(entry.value("y", 0)) + " " +
           std::to_string(entry.value("z", 0));
}
}

WorldWhisperModule::WorldWhisperModule() : Module("WorldWhisper", "Remembers biomes and places in each world.") {
    masterEnabled = true;
    enabled = true;
}

void WorldWhisperModule::saveConfig(nlohmann::json& j) {
    Module::saveConfig(j);
    j["atlasVisible"] = mAtlasVisible;
    j["recordServers"] = mRecordServers;
    j["serverSlot"] = mServerSlot;
    j["diaryBookX"] = mBook.x;
    j["diaryBookY"] = mBook.y;
    j["diaryButtonX"] = mButton.x;
    j["diaryButtonY"] = mButton.y;
}

void WorldWhisperModule::loadConfig(const nlohmann::json& j) {
    Module::loadConfig(j);
    std::lock_guard lock(mMutex);
    if (j.contains("atlasVisible") && j["atlasVisible"].is_boolean()) mAtlasVisible = j["atlasVisible"].get<bool>();
    const auto position = [&j](const char* key, float& value) {
        if (j.contains(key) && j[key].is_number()) value = std::clamp(j[key].get<float>(), 0.0f, 1.0f);
    };
    if (j.contains("recordServers") && j["recordServers"].is_boolean()) mRecordServers = j["recordServers"].get<bool>();
    if (j.contains("serverSlot") && j["serverSlot"].is_number_integer())
        mServerSlot = std::clamp(j["serverSlot"].get<int>(), 1, 10);
    position("diaryBookX", mBook.x);
    position("diaryBookY", mBook.y);
    position("diaryButtonX", mButton.x);
    position("diaryButtonY", mButton.y);
    mAtlasDirty = true;
}

bool WorldWhisperModule::showInLegacyMenu(std::string_view key) const {
    return key.rfind("diary", 0) != 0;  // saved positions are not settings
}

void WorldWhisperModule::onInit() {
    connectLauncher();
    using namespace bedrocktools::events;
    bus().subscribe<LevelStateEvent>([this](auto& event) {
        std::lock_guard lock(mMutex);
        if (event.phase == LevelPhase::Destroyed) {
            if (event.level != mLevel && !mOnServer) return;
            leaveWorld();
            return;
        }
        if (!event.levelId || event.levelId->empty()) return;
        mOnServer = false;
        mLevel = event.level;
        mWorldId = *event.levelId;
        mWorldName = event.levelName ? *event.levelName : std::string{};
        mReady = mHasLast = mFailed = false;
        mSeenDimension = -1;
        mAtlasDirty = true;
        worldwhisper::diag::log("world loaded: '%s'", mWorldName.c_str());
    });
    bus().subscribe<LocalPlayerTickEvent>([this](auto& event) { onTick(event.player); });
    worldwhisper::diag::log("signatures: biome=%s dimension=%s level=%s",
        bedrocktools::memory::resolve(SignatureId::BlockSourceGetBiome) ? "ok" : "MISSING",
        bedrocktools::memory::resolve(SignatureId::BlockSourceGetDimensionId) ? "ok" : "MISSING",
        bedrocktools::memory::resolve(SignatureId::LevelInit) ? "ok" : "MISSING");
}

void WorldWhisperModule::leaveWorld() {
    mLevel = nullptr;
    mWorldId.clear();
    mReady = mHasLast = mFailed = mOnServer = false;
    mSeenDimension = -1;
    if (mView.focus != worldwhisper::diary::Field::None && mApi.input && mApi.input->hideKeyboard) mApi.input->hideKeyboard();
    mView = {};
    mAtlasDirty = true;
}

void WorldWhisperModule::onTick(void* actor) {
    std::lock_guard lock(mMutex);
    if (!enabled || !actor) return;
    mLastTickMs = steadyMs();
    if (++mTicks % 20 != 0) return;
    // A server gives no level id, so the player picks which server diary to write in.
    if (mWorldId.empty()) {
        if (!mRecordServers) return;
        mOnServer = true;
        mWorldId = "server-slot-" + std::to_string(mServerSlot);
        mWorldName = "Server " + std::to_string(mServerSlot);
        mReady = mHasLast = mFailed = false;
        mSeenDimension = -1;
        worldwhisper::diag::log("recording server slot %d", mServerSlot);
    }

    const auto* player = static_cast<const bedrocktools::sdk::Player*>(actor);
    const auto position = player->position();
    if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z)) return;

    std::uintptr_t dimension = 0, source = 0, vtable = 0;
    if (!safeRead(reinterpret_cast<std::uintptr_t>(actor) + offsets::Actor::mDimension, &dimension, sizeof(dimension))) return;
    if (!safeRead(dimension + offsets::Dimension::mBlockSource, &source, sizeof(source))) return;
    if (!safeRead(source, &vtable, sizeof(vtable))) return;

    const int dimensionId = reinterpret_cast<bedrocktools::sdk::BlockSource*>(source)->dimensionId();
    if (dimensionId < 0 || dimensionId > 2) return;

    using GetBiome = void* (*)(void*, const int*);
    const auto getBiome = reinterpret_cast<GetBiome>(bedrocktools::memory::resolve(SignatureId::BlockSourceGetBiome));
    if (!getBiome) return;
    const int block[3]{static_cast<int>(std::floor(position.x)), static_cast<int>(std::floor(position.y)),
                       static_cast<int>(std::floor(position.z))};
    const auto biome = reinterpret_cast<std::uintptr_t>(getBiome(reinterpret_cast<void*>(source), block));
    if (!biome) return;
    const auto name = readBiomeName(biome + BiomeNameOffset);
    if (name.empty()) {
        worldwhisper::diag::logOnce("biome-name", "biome name unreadable: layout may not match this version");
        return;
    }
    if (dimensionId != mSeenDimension) {
        mSeenDimension = dimensionId;
        mSettled = 0;
        mHasLast = false;
    }
    const bool sameBiome = name == mSeenBiome;
    mSeenBiome = name;
    if (++mSettled < 5 || !sameBiome || (dimensionId == 1 && block[1] < 0)) return;
    mLast = {block[0], block[1], block[2], dimensionId, name};
    mHasLast = true;

    if (!mReady && !mFailed) openSave();
    if (!mReady) return;

    const auto key = std::to_string(dimensionId) + "/" + name;
    if (mData["biomes"].contains(key)) return;
    mData["biomes"][key] = {{"x", block[0]}, {"y", block[1]}, {"z", block[2]},
                            {"discoveredAt", static_cast<long long>(std::time(nullptr))}};
    const auto before = mData["milestones"];
    const auto now = static_cast<long long>(std::time(nullptr));
    if (dimensionId == 1) addMilestone("firstNether", now);
    if (dimensionId == 2) addMilestone("firstEnd", now);
    if (write()) {
        worldwhisper::diag::log("new biome: %s (%d %d %d)", key.c_str(), block[0], block[1], block[2]);
    } else {
        mData["biomes"].erase(key);
        mData["milestones"] = before;
    }
    mAtlasDirty = true;
}

bool WorldWhisperModule::write() {
    return worldwhisper::storage::save(mFile, mData.dump(2, ' ', false, nlohmann::json::error_handler_t::replace));
}

// Saves live beside the other mods' folders in the launcher's media directory.
void WorldWhisperModule::openSave() {
    namespace storage = worldwhisper::storage;
    const auto media = std::filesystem::path("/storage/emulated/0/Android/media") / packageName() / "WorldWhisper/worlds";
    const auto own = bedrocktools::core::Runtime::get().dataDirectory() / "worlds";  // used up to 1.0.0

    mInMedia = storage::writable(media);
    const auto directory = mInMedia ? media : own;
    if (!mInMedia) storage::writable(own);

    const auto name = fileNameFor(mWorldId);
    mFile = (directory / name).string();
    mData = {{"version", 2}, {"worldName", mWorldName},
             {"biomes", nlohmann::json::object()}, {"memories", nlohmann::json::array()}};

    const auto loaded = storage::load({media, own}, name, [](const std::string& text) {
        const auto json = nlohmann::json::parse(text, nullptr, false);
        if (!json.is_object() || !json.contains("biomes") || !json["biomes"].is_object() ||
            !json.contains("memories") || !json["memories"].is_array()) return storage::Check::Bad;
        const auto version = json.find("version");
        if (version != json.end() && (!version->is_number_integer() || version->get<int>() > 2))
            return storage::Check::Newer;
        return storage::Check::Good;
    });
    const auto fail = [this](const char* reason) {
        mFailed = true;
        mProblem = reason;
        mAtlasDirty = true;
        worldwhisper::diag::log("%s: %s", reason, mFile.c_str());
    };
    if (loaded.status == storage::Status::Newer) return fail("Save is from a newer version");
    if (loaded.status == storage::Status::Damaged) return fail("Save file is damaged");

    if (loaded.status == storage::Status::Loaded) {
        mData = nlohmann::json::parse(loaded.text, nullptr, false);
        std::error_code error;
        // Keep the bytes we are about to replace if they differ from what was loaded.
        if (loaded.from != mFile && std::filesystem::exists(mFile, error))
            std::filesystem::copy_file(mFile, mFile + ".replaced", std::filesystem::copy_options::overwrite_existing, error);
        if (mData.value("version", 1) < 2 && !storage::writeFile(mFile + ".bak", loaded.text))
            return fail("Could not back up the old save");
    }
    // Move a copy found elsewhere into place before upgrade() can write, so .prev stays good.
    if (loaded.status == storage::Status::Loaded && loaded.from != mFile && !storage::writeFile(mFile, loaded.text))
        return fail("Could not move the save");
    try {
        upgrade();
    } catch (const nlohmann::json::exception&) {
        return fail("Save file is damaged");
    }
    mReady = true;
    mAtlasDirty = true;
    worldwhisper::diag::log("save file: %s", mFile.c_str());
}

bool WorldWhisperModule::addMilestone(const char* key, long long when) {
    if (mData["milestones"].contains(key)) return false;
    mData["milestones"][key] = when;
    worldwhisper::diag::log("milestone: %s", key);
    return true;
}

// Brings a 0.1.0 save up to the 0.2.0 layout. The old file is kept as .bak.
void WorldWhisperModule::upgrade() {
    const bool old = mData.value("version", 1) < 2;
    if (!mData.contains("milestones") || !mData["milestones"].is_object()) mData["milestones"] = nlohmann::json::object();

    bool cleaned = false;
    std::vector<std::string> impossible;
    for (auto& [key, biome] : mData["biomes"].items()) {
        if (key.rfind("1/", 0) == 0 && biome.value("y", 0) < 0) impossible.push_back(key);
    }
    for (const auto& key : impossible) {
        mData["biomes"].erase(key);
        cleaned = true;
    }

    int next = mData.value("nextMemory", 1);
    for (auto& memory : mData["memories"]) {
        int number = memory.value("number", 0);
        const auto title = memory.value("title", std::string{});
        if (number == 0 && title.rfind("Memory ", 0) == 0) number = std::atoi(title.c_str() + 7);
        if (number <= 0) number = next;
        memory["number"] = number;
        next = std::max(next, number + 1);
        addMilestone("firstMemory", memory.value("createdAt", 0LL));
    }
    mData["nextMemory"] = next;

    for (auto& [key, biome] : mData["biomes"].items()) {
        const auto when = biome.value("discoveredAt", 0LL);
        if (key.rfind("1/", 0) == 0) addMilestone("firstNether", when);
        if (key.rfind("2/", 0) == 0) addMilestone("firstEnd", when);
    }

    if (!old && !cleaned) return;
    mData["version"] = 2;
    if (std::filesystem::exists(mFile)) write();
}

void WorldWhisperModule::buildModel() {
    mModel = {};
    mModel.world = mWorldName;
    mModel.server = mOnServer;
    if (!mReady) {
        mModel.message = mFailed ? mProblem : std::string("Your diary is not ready yet");
        return;
    }
    const auto date = [](long long when) {
        const std::time_t time = static_cast<std::time_t>(when);
        std::tm local{};
        char text[32]{};
        if (localtime_r(&time, &local)) std::strftime(text, sizeof(text), "%d/%m %H:%M", &local);
        return std::string(text);
    };
    try {
        int perDimension[3]{};
        for (auto& [key, biome] : mData["biomes"].items()) {
            const int dimension = std::clamp(std::atoi(key.c_str()), 0, 2);
            const auto name = shortBiome(key.substr(key.find('/') + 1));
            const auto when = biome.value("discoveredAt", 0LL);
            ++perDimension[dimension];
            mModel.entries.push_back({"b" + key, "Discovered " + name, "", date(when),
                dimensionName(dimension) + std::string("  ") + place(biome), true, biome.value("starred", false), when});
        }
        const auto memories = mData["memories"].size();
        for (const auto& memory : mData["memories"]) {
            const auto when = memory.value("createdAt", 0LL);
            const auto where = memory.value("hasCoords", true)
                ? dimensionName(memory.value("dimension", 0)) + std::string("  ") + place(memory) : std::string();
            mModel.entries.push_back({"m" + std::to_string(memory.value("number", 0)),
                memory.value("title", std::string("Memory")), memory.value("text", std::string()), date(when), where,
                false, memory.value("starred", false), when});
        }

        static constexpr const char* Keys[3]{"firstNether", "firstEnd", "firstMemory"};
        static constexpr const char* Names[3]{"First Nether visit", "First End visit", "First memory"};
        const auto& milestones = mData["milestones"];
        std::vector<std::pair<long long, std::string>> events;
        for (const auto& entry : mModel.entries) events.emplace_back(entry.when, entry.title);
        int reached = 0;
        for (int i = 0; i < 3; ++i) {
            if (!milestones.contains(Keys[i])) continue;
            ++reached;
            events.emplace_back(milestones.value(Keys[i], 0LL), Names[i]);
        }
        std::stable_sort(events.begin(), events.end(), [](const auto& a, const auto& b) { return a.first > b.first; });

        auto& rows = mModel.rows;
        if (mView.section == 0) {
            rows = {"Biomes: " + std::to_string(mData["biomes"].size()),
                    "Overworld " + std::to_string(perDimension[0]) + ", Nether " + std::to_string(perDimension[1]) +
                        ", End " + std::to_string(perDimension[2]),
                    "Memories: " + std::to_string(memories),
                    "Milestones: " + std::to_string(reached) + "/3",
                    mInMedia ? "Saved in Android/media" : "Saved in the private folder", "Recently:"};
            for (std::size_t i = 0; i < events.size() && i < 4; ++i) rows.push_back(events[i].second);
        } else if (mView.section == 1) {
            for (const auto& entry : mModel.entries) {
                if (!entry.automatic) continue;
                rows.push_back(entry.title.substr(11));  // without "Discovered "
                rows.push_back("   " + entry.where);
            }
        } else if (mView.section == 3) {
            for (const auto& [when, text] : events) rows.push_back(date(when) + "  " + text);
        } else if (mView.section == 4) {
            for (int i = 0; i < 3; ++i)
                rows.push_back(std::string(milestones.contains(Keys[i]) ? "[x] " : "[ ] ") + Names[i]);
        }
    } catch (const nlohmann::json::exception&) {
        mModel.entries.clear();
        mModel.message = "A saved record is damaged";
    }
}

// Caller holds mMutex and mReady is true.
void WorldWhisperModule::saveEntry() {
    if (mView.title.empty()) {
        mModel.status = "Add a title first";
        return;
    }
    const auto before = mData;
    const auto now = static_cast<long long>(std::time(nullptr));
    nlohmann::json* target = nullptr;
    for (auto& memory : mData["memories"])
        if ("m" + std::to_string(memory.value("number", 0)) == mView.editing) target = &memory;
    if (!target) {
        const int number = mData.value("nextMemory", 1);
        mData["memories"].push_back({{"number", number}, {"createdAt", now}, {"hasCoords", false}});
        mData["nextMemory"] = number + 1;
        target = &mData["memories"].back();
        addMilestone("firstMemory", now);
    }
    (*target)["title"] = mView.title;
    (*target)["text"] = mView.text;
    // An edited entry keeps the place where it was first written.
    const bool had = !mView.editing.empty() && target->value("hasCoords", true) && target->contains("x");
    if (mView.attach && !had && mHasLast) {
        (*target)["dimension"] = mLast.dimension;
        (*target)["biome"] = mLast.biome;
        (*target)["x"] = mLast.x;
        (*target)["y"] = mLast.y;
        (*target)["z"] = mLast.z;
    }
    (*target)["hasCoords"] = mView.attach && target->contains("x");
    const auto key = "m" + std::to_string(target->value("number", 0));
    if (!write()) {
        mData = before;
        mModel.status = "Could not save";
        return;
    }
    mView.form = false;
    mView.selected = key;
    mView.filter = 0;
    mView.starredOnly = false;
    mView.search.clear();
    mView.page = 0;
}

void WorldWhisperModule::toggleStar() {
    const auto before = mData;
    const auto& key = mView.selected;
    if (key.empty()) return;
    nlohmann::json* record = nullptr;
    if (key[0] == 'b' && mData["biomes"].contains(key.substr(1))) record = &mData["biomes"][key.substr(1)];
    for (auto& memory : mData["memories"])
        if ("m" + std::to_string(memory.value("number", 0)) == key) record = &memory;
    if (!record) return;
    (*record)["starred"] = !record->value("starred", false);
    if (!write()) mData = before;
}

void WorldWhisperModule::deleteEntry() {
    auto& memories = mData["memories"];
    for (std::size_t i = 0; i < memories.size(); ++i) {
        if ("m" + std::to_string(memories[i].value("number", 0)) != mView.selected) continue;
        const auto before = mData;
        memories.erase(i);
        if (write()) mView.selected.clear();
        else mData = before;
        return;
    }
}

void WorldWhisperModule::connectLauncher() {
    gModule = this;
    void* preloader = dlopen("libpreloader.so", RTLD_NOW);
    if (!preloader) return;
    using GetInput = worldwhisper::launcher::Input* (*)();
    if (const auto get = reinterpret_cast<GetInput>(dlsym(preloader, "GetPreloaderInput"))) mApi.input = get();
    mApi.submit = reinterpret_cast<decltype(mApi.submit)>(dlsym(preloader,
        "_ZN2pl7modmenu18submitDrawCommandsENSt6__ndk117basic_string_viewIcNS1_11char_traitsIcEEEENS1_4spanIKNS0_11DrawCommandELm18446744073709551615EEE"));
    mApi.image = reinterpret_cast<decltype(mApi.image)>(dlsym(preloader,
        "_ZN2pl7modmenu13registerImageENSt6__ndk117basic_string_viewIcNS1_11char_traitsIcEEEENS1_4spanIKhLm18446744073709551615EEEii"));
    if (mApi.input) {
        if (mApi.input->registerTouch) mApi.input->registerTouch(&WorldWhisperModule::touchThunk);
        if (mApi.input->registerKey) mApi.input->registerKey(&WorldWhisperModule::keyThunk);
        if (mApi.input->registerText) mApi.input->registerText(&WorldWhisperModule::textThunk);
    }
    if (!mApi.input || !mApi.submit || !mApi.image) worldwhisper::diag::log("launcher UI functions missing");
}

bool WorldWhisperModule::touchThunk(int action, int pointer, float x, float y) {
    return gModule && gModule->onTouch(action, pointer, x, y);
}
bool WorldWhisperModule::keyThunk(int code, unsigned, bool down) { return gModule && gModule->onKey(code, down); }
bool WorldWhisperModule::textThunk(const char* text, std::size_t size) {
    return gModule && text && gModule->onText(std::string(text, size));
}

bool WorldWhisperModule::onKey(int code, bool down) {
    using worldwhisper::diary::Field;
    bool close = false;
    {
        std::lock_guard lock(mMutex);
        if (!enabled || !mShown || mView.focus == Field::None) return false;
        if (!down) return true;
        auto& value = mView.focus == Field::Title ? mView.title : mView.focus == Field::Text ? mView.text : mView.search;
        if (code == 67) worldwhisper::diary::eraseLast(value);            // backspace
        else if (code == 66 && mView.focus == Field::Text) value += '\n';  // enter
        else if (code == 66 || code == 4 || code == 111) close = true;     // enter, back, escape
        if (close) mView.focus = Field::None;
        mAtlasDirty = true;
    }
    if (close && mApi.input->hideKeyboard) mApi.input->hideKeyboard();
    return true;
}

bool WorldWhisperModule::onText(const std::string& text) {
    using worldwhisper::diary::Field;
    std::lock_guard lock(mMutex);
    if (!enabled || !mShown || mView.focus == Field::None) return false;
    auto& value = mView.focus == Field::Title ? mView.title : mView.focus == Field::Text ? mView.text : mView.search;
    const std::size_t limit = mView.focus == Field::Text ? 400 : 60;
    for (std::size_t i = 0; i < text.size();) {
        std::size_t next = i + 1;
        while (next < text.size() && (text[next] & 0xC0) == 0x80) ++next;
        const bool control = static_cast<unsigned char>(text[i]) < 32 && !(text[i] == '\n' && mView.focus == Field::Text);
        if (!control && worldwhisper::diary::glyphs(value) < limit) value.append(text, i, next - i);
        i = next;
    }
    if (mView.focus == Field::Search) mView.page = 0;
    mAtlasDirty = true;
    return true;
}

bool WorldWhisperModule::onTouch(int action, int pointer, float x, float y) {
    namespace diary = worldwhisper::diary;
    using diary::Act;
    diary::Result result;
    bool showKeys = false, hideKeys = false;
    int slot = 0;
    {
        std::lock_guard lock(mMutex);
        if (!enabled || !mShown) {
            mGesture.reset();
            return false;
        }
        result = mGesture.handle(action, pointer, x, y, mScreenW, mScreenH, mScreen, mBook, mButton);
        const bool wasConfirming = mView.confirmDelete;
        if (result.act != Act::None) {
            mView.confirmDelete = false;
            mModel.status.clear();
        }
        switch (result.act) {
        case Act::Toggle: mAtlasVisible = !mAtlasVisible; break;
        case Act::Close: mAtlasVisible = false; break;
        case Act::Section: mView.section = result.arg; mView.page = 0; mView.form = false; break;
        case Act::Filter:
            if (result.arg < 3) mView.filter = result.arg;
            else if (result.arg == 3) mView.oldestFirst = !mView.oldestFirst;
            else mView.starredOnly = !mView.starredOnly;
            mView.page = 0;
            break;
        case Act::Select: {
            const auto list = diary::visible(mView, mModel);
            if (result.arg >= 0 && static_cast<std::size_t>(result.arg) < list.size()) {
                mView.selected = list[result.arg]->key;
                mView.form = false;
            }
            break;
        }
        case Act::Prev: --mView.page; break;
        case Act::Next: ++mView.page; break;
        case Act::NewEntry:
            if (!mReady) break;
            mView.section = 2;
            // An unfinished new entry is kept if the button is tapped again.
            if (!mView.editing.empty()) mView.title.clear(), mView.text.clear(), mView.editing.clear(), mView.attach = true;
            mView.form = true;
            break;
        case Act::Edit:
            for (const auto& entry : mModel.entries) {
                if (entry.key != mView.selected || entry.automatic) continue;
                mView.editing = entry.key;
                mView.title = entry.title;
                mView.text = entry.text;
                mView.attach = !entry.where.empty();
                mView.form = true;
            }
            break;
        case Act::Focus: mView.focus = static_cast<diary::Field>(result.arg); showKeys = true; break;
        case Act::Done: mView.focus = diary::Field::None; hideKeys = true; break;
        case Act::Attach: mView.attach = !mView.attach; break;
        case Act::Cancel:
            mView.form = false;
            mView.title.clear();
            mView.text.clear();
            mView.editing.clear();
            mView.attach = true;
            break;
        case Act::Save:
            if (!mReady) break;
            saveEntry();
            if (!mView.form) mView.title.clear(), mView.text.clear(), mView.editing.clear(), mView.attach = true;
            break;
        case Act::Star: if (mReady) toggleStar(); break;
        case Act::Delete:
            if (!wasConfirming) mView.confirmDelete = true;
            else if (mReady) deleteEntry();
            break;
        case Act::Slot: slot = std::clamp(mServerSlot + result.arg, 1, 10); break;
        default: break;
        }
        if (slot && mOnServer && slot != mServerSlot) {
            mServerSlot = slot;
            leaveWorld();  // the next tick opens the other diary
            mView.section = 0;
        }
        if (result.redraw) mAtlasDirty = true;
    }
    if (showKeys && mApi.input->showKeyboard) mApi.input->showKeyboard();
    if (hideKeys && mApi.input->hideKeyboard) mApi.input->hideKeyboard();
    if (result.save || slot || result.act == Act::Toggle || result.act == Act::Close)
        bedrocktools::config::ConfigManager::get().save();
    return result.consume;
}

// Caller holds mMutex.
void WorldWhisperModule::render() {
    namespace diary = worldwhisper::diary;
    static constexpr const char* Ids[3]{"ww_book", "ww_closed", "ww_open"};
    if (!mImages && mApi.image) {
        mImages = true;
        const worldwhisper::art::Image images[3]{worldwhisper::art::book(), worldwhisper::art::icon(false),
                                                 worldwhisper::art::icon(true)};
        for (int i = 0; i < 3; ++i)
            if (!mApi.image(Ids[i], std::strlen(Ids[i]), images[i].rgba.data(), images[i].rgba.size(),
                            images[i].w, images[i].h))
                worldwhisper::diag::log("could not load texture %s", Ids[i]);
    }
    mScreen = diary::build(mView, mModel, mScreenW, mScreenH, mBook, mButton, mAtlasVisible);
    mCommands.clear();
    for (const auto& item : mScreen.items) {
        worldwhisper::launcher::DrawCommand command{};
        command.type = item.kind == diary::Kind::Text ? 0 : item.kind == diary::Kind::Rect ? 3 : 6;
        command.x = item.r.x;
        command.y = item.r.y;
        command.w = item.r.w;
        command.h = item.r.h;
        command.color = item.color;
        command.size = item.size;
        command.text = item.text;
        if (item.kind == diary::Kind::Image) command.imageId = Ids[static_cast<int>(item.art)];
        mCommands.push_back(std::move(command));
    }
}

// Caller holds mMutex.
void WorldWhisperModule::hide() {
    if (mShown && mApi.submit) mApi.submit(moduleId.data(), moduleId.size(), nullptr, 0);
    mShown = false;
    mGesture.reset();
    if (mView.focus != worldwhisper::diary::Field::None) {
        mView.focus = worldwhisper::diary::Field::None;
        if (mApi.input && mApi.input->hideKeyboard) mApi.input->hideKeyboard();
    }
}

void WorldWhisperModule::onFrame() {
    EGLint width = 0, height = 0;
    const auto display = eglGetCurrentDisplay();
    const auto surface = eglGetCurrentSurface(EGL_DRAW);
    eglQuerySurface(display, surface, EGL_WIDTH, &width);
    eglQuerySurface(display, surface, EGL_HEIGHT, &height);

    std::lock_guard lock(mMutex);
    // Servers may send no unload event: the player no longer ticking means we left.
    if (mOnServer && steadyMs() - mLastTickMs > 3000) leaveWorld();
    // Only inside a world, and out of the way of the inventory and chat.
    if (mWorldId.empty() || width <= 0 || height <= 0 || ModuleRegistry::get().keybindBlocked() || !mApi.input ||
        !mApi.submit) {
        hide();
        return;
    }
    const bool resized = mScreenW != static_cast<float>(width) || mScreenH != static_cast<float>(height);
    mScreenW = static_cast<float>(width);
    mScreenH = static_cast<float>(height);
    if (mAtlasDirty.exchange(false) || resized || !mShown) {
        const auto status = mModel.status;
        buildModel();
        mModel.status = status;
        render();
        mShown = true;
    }
    mApi.submit(moduleId.data(), moduleId.size(), mCommands.data(), mCommands.size());
}

void WorldWhisperModule::onDisable() {
    std::lock_guard lock(mMutex);
    hide();
}

void WorldWhisperModule::onEnable() {
    mAtlasDirty = true;
}

bool WorldWhisperModule::onMenuConfigChanged(std::string_view key, std::string_view value) {
    std::lock_guard lock(mMutex);
    if (key == "recordServers" || key == "serverSlot") {
        if (key == "recordServers") mRecordServers = value == "true";
        else mServerSlot = std::clamp(std::atoi(std::string(value).c_str()), 1, 10);
        if (mOnServer) leaveWorld();  // reopened on the next tick
    } else if (key == "atlasVisible") {
        mAtlasVisible = value == "true";
    } else {
        return false;
    }
    mAtlasDirty = true;
    return true;
}
