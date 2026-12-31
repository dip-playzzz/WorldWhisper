// WorldWhisper (GPL-3.0-or-later). Game reads follow BedrockTools (MIT, RadiantByte).
#include "worldwhisper.hpp"

#include "core/Diag.hpp"
#include "core/Runtime.hpp"
#include "modules/ModuleRegistry.hpp"
#include <bedrocktools/memory/Signatures.hpp>
#include <bedrocktools/sdk/world/Actor.hpp>
#include <bedrocktools/sdk/world/BlockSource.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

namespace {
using bedrocktools::memory::SignatureId;
namespace offsets = bedrocktools::sdk::offsets;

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
    j["saveMemoryButton"] = false;
    j["atlasVisible"] = mAtlasVisible;
    j["atlasNextPageButton"] = false;
    j["deleteMemoryNumber"] = mDeleteNumber;
    j["deleteMemoryButton"] = false;
}

void WorldWhisperModule::loadConfig(const nlohmann::json& j) {
    Module::loadConfig(j);
    std::lock_guard lock(mMutex);
    if (j.contains("atlasVisible") && j["atlasVisible"].is_boolean()) mAtlasVisible = j["atlasVisible"].get<bool>();
    if (j.contains("deleteMemoryNumber") && j["deleteMemoryNumber"].is_number_integer())
        mDeleteNumber = j["deleteMemoryNumber"].get<int>();
    mAtlasDirty = true;
}

void WorldWhisperModule::onInit() {
    using namespace bedrocktools::events;
    bus().subscribe<LevelStateEvent>([this](auto& event) {
        std::lock_guard lock(mMutex);
        if (event.phase == LevelPhase::Destroyed) {
            if (event.level != mLevel) return;
            mLevel = nullptr;
            mWorldId.clear();
            mReady = mHasLast = false;
            mAtlasDirty = true;
            return;
        }
        if (!event.levelId || event.levelId->empty()) return;
        mLevel = event.level;
        mWorldId = *event.levelId;
        mWorldName = event.levelName ? *event.levelName : std::string{};
        mReady = mHasLast = false;
        mAtlasDirty = true;
        worldwhisper::diag::log("world loaded: '%s'", mWorldName.c_str());
    });
    bus().subscribe<LocalPlayerTickEvent>([this](auto& event) { onTick(event.player); });
    worldwhisper::diag::log("signatures: biome=%s dimension=%s level=%s",
        bedrocktools::memory::resolve(SignatureId::BlockSourceGetBiome) ? "ok" : "MISSING",
        bedrocktools::memory::resolve(SignatureId::BlockSourceGetDimensionId) ? "ok" : "MISSING",
        bedrocktools::memory::resolve(SignatureId::LevelInit) ? "ok" : "MISSING");
}

void WorldWhisperModule::onTick(void* actor) {
    std::lock_guard lock(mMutex);
    if (!enabled || !actor || mWorldId.empty() || ++mTicks % 20 != 0) return;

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
    mLast = {block[0], block[1], block[2], dimensionId, name};
    mHasLast = true;

    if (!mReady) {
        const auto directory = bedrocktools::core::Runtime::get().dataDirectory() / "worlds";
        std::error_code error;
        std::filesystem::create_directories(directory, error);
        mFile = (directory / fileNameFor(mWorldId)).string();
        mData = {{"version", 2}, {"worldName", mWorldName},
                 {"biomes", nlohmann::json::object()}, {"memories", nlohmann::json::array()}};
        if (std::filesystem::exists(mFile, error)) {
            std::ifstream input(mFile);
            auto loaded = nlohmann::json::parse(input, nullptr, false);
            // Never overwrite a file that cannot be understood.
            if (!loaded.is_object() || !loaded.contains("biomes") || !loaded["biomes"].is_object() ||
                !loaded.contains("memories") || !loaded["memories"].is_array()) {
                worldwhisper::diag::logOnce("bad-file", "save file is damaged, not touching it: %s", mFile.c_str());
                return;
            }
            mData = std::move(loaded);
        }
        try {
            upgrade();
        } catch (const nlohmann::json::exception&) {
            worldwhisper::diag::logOnce("bad-file", "save file is damaged, not touching it: %s", mFile.c_str());
            return;
        }
        mReady = true;
        mAtlasDirty = true;
    }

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
    const auto temporary = mFile + ".tmp";
    {
        std::ofstream output(temporary, std::ios::trunc);
        output << mData.dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
        output.flush();
        if (!output) return false;
    }
    std::error_code error;
    std::filesystem::rename(temporary, mFile, error);
    return !error;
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

    if (!old) return;
    std::error_code error;
    std::filesystem::copy_file(mFile, mFile + ".bak", std::filesystem::copy_options::skip_existing, error);
    mData["version"] = 2;
    if (!error) write();
}

void WorldWhisperModule::saveMemory() {
    if (!mHasLast) return;
    const auto before = mData;
    const int number = mData.value("nextMemory", 1);
    const auto now = static_cast<long long>(std::time(nullptr));
    const auto title = "Memory " + std::to_string(number);
    mData["memories"].push_back({{"number", number}, {"title", title}, {"dimension", mLast.dimension},
        {"biome", mLast.biome}, {"x", mLast.x}, {"y", mLast.y}, {"z", mLast.z}, {"createdAt", now}});
    mData["nextMemory"] = number + 1;
    addMilestone("firstMemory", now);
    if (write()) worldwhisper::diag::log("saved %s", title.c_str());
    else mData = before;
}

void WorldWhisperModule::deleteMemory() {
    auto& memories = mData["memories"];
    for (std::size_t i = 0; i < memories.size(); ++i) {
        if (memories[i].value("number", 0) != mDeleteNumber) continue;
        const auto before = mData;
        memories.erase(i);
        if (write()) worldwhisper::diag::log("deleted Memory %d", mDeleteNumber);
        else mData = before;
        return;
    }
    worldwhisper::diag::log("no Memory %d to delete", mDeleteNumber);
}

void WorldWhisperModule::buildAtlas() {
    mLines.clear();
    if (!mAtlasVisible || !mReady) return;
    std::vector<std::string> pages[3];
    try {
        for (auto& [key, biome] : mData["biomes"].items()) {
            const auto slash = key.find('/');
            if (slash == std::string::npos) continue;
            pages[0].push_back(shortBiome(key.substr(slash + 1)) + " - " +
                               dimensionName(std::atoi(key.c_str())) + " - " + place(biome));
        }
        for (const auto& memory : mData["memories"]) {
            pages[1].push_back(memory.value("title", std::string("Memory")) + " - " +
                shortBiome(memory.value("biome", std::string{})) + " - " +
                dimensionName(memory.value("dimension", 0)) + " - " + place(memory));
        }
        const auto& milestones = mData["milestones"];
        pages[2].push_back(std::string(milestones.contains("firstNether") ? "[x]" : "[ ]") + " First Nether visit");
        pages[2].push_back(std::string(milestones.contains("firstEnd") ? "[x]" : "[ ]") + " First End visit");
        pages[2].push_back(std::string(milestones.contains("firstMemory") ? "[x]" : "[ ]") + " First memory");
    } catch (const nlohmann::json::exception&) {
        mLines = {"WorldWhisper: a saved record is damaged"};
        return;
    }

    constexpr std::size_t PerPage = 8;
    static constexpr const char* Titles[3]{"Biomes", "Memories", "Milestones"};
    int total = 0;
    for (const auto& page : pages) total += static_cast<int>(std::max<std::size_t>(1, (page.size() + PerPage - 1) / PerPage));
    int wanted = mAtlasPage % total;
    for (int section = 0; section < 3; ++section) {
        const auto count = static_cast<int>(std::max<std::size_t>(1, (pages[section].size() + PerPage - 1) / PerPage));
        if (wanted >= count) { wanted -= count; continue; }
        mLines.push_back(std::string("WorldWhisper Atlas - ") + Titles[section] + " " +
                         std::to_string(wanted + 1) + "/" + std::to_string(count));
        for (std::size_t i = wanted * PerPage; i < pages[section].size() && i < (wanted + 1) * PerPage; ++i)
            mLines.push_back(pages[section][i]);
        if (pages[section].empty()) mLines.push_back("Nothing yet");
        return;
    }
}

void WorldWhisperModule::onFrame() {
    std::lock_guard lock(mMutex);
    if (mAtlasDirty) {
        buildAtlas();
        mAtlasDirty = false;
        if (mLines.empty()) submitDrawCommands(moduleId, {});
    }
    if (mLines.empty()) return;

    std::vector<PLModMenu_DrawCommand> commands;
    PLModMenu_DrawCommand background{};
    background.type = PL_DRAW_RECT_FILLED;
    background.x = 40.0f;
    background.y = 90.0f;
    background.w = 680.0f;
    background.h = 24.0f + 34.0f * static_cast<float>(mLines.size());
    background.color = 0xD02B2117U;
    commands.push_back(background);
    for (std::size_t i = 0; i < mLines.size(); ++i) {
        PLModMenu_DrawCommand text{};
        text.type = PL_DRAW_TEXT;
        text.x = 56.0f;
        text.y = 102.0f + 34.0f * static_cast<float>(i);
        text.w = 650.0f;
        text.h = 30.0f;
        text.size = i == 0 ? 26.0f : 22.0f;
        text.color = i == 0 ? 0xFFF2D58AU : 0xFFF4EBD9U;
        text.text = mLines[i].c_str();
        commands.push_back(text);
    }
    submitDrawCommands(moduleId, commands);
}

void WorldWhisperModule::onDisable() {
    submitDrawCommands(moduleId, {});
}

void WorldWhisperModule::onEnable() {
    mAtlasDirty = true;
}

bool WorldWhisperModule::onMenuConfigChanged(std::string_view key, std::string_view value) {
    std::lock_guard lock(mMutex);
    if (key == "atlasVisible") {
        mAtlasVisible = value == "true";
    } else if (key == "atlasNextPageButton") {
        ++mAtlasPage;
    } else if (key == "deleteMemoryNumber") {
        mDeleteNumber = std::atoi(std::string(value).c_str());
    } else if (key == "saveMemoryButton" || key == "deleteMemoryButton") {
        if (!mReady) worldwhisper::diag::log("join a local world first");
        else if (key == "saveMemoryButton") saveMemory();
        else deleteMemory();
    } else {
        return false;
    }
    mAtlasDirty = true;
    return true;
}
