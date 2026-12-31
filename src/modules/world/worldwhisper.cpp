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
    j["atlasNextSectionButton"] = false;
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
            mSeenDimension = -1;
            mAtlasDirty = true;
            return;
        }
        if (!event.levelId || event.levelId->empty()) return;
        mLevel = event.level;
        mWorldId = *event.levelId;
        mWorldName = event.levelName ? *event.levelName : std::string{};
        mReady = mHasLast = false;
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
    if (!mAtlasVisible) return;
    if (!mReady) {
        mLines = {"Living Atlas", "Join a local world to open your journal"};
        return;
    }
    static constexpr const char* Sections[5]{"Overview", "Biomes", "Memories", "Timeline", "Milestones"};
    std::vector<std::string> rows;
    try {
        const auto& biomes = mData["biomes"];
        const auto& memories = mData["memories"];
        const auto& milestones = mData["milestones"];
        std::vector<std::pair<long long, std::string>> events;
        std::vector<std::pair<long long, std::string>> found;
        std::vector<std::pair<long long, std::string>> saved;
        int perDimension[3]{};
        for (auto& [key, biome] : biomes.items()) {
            const int dimension = std::clamp(std::atoi(key.c_str()), 0, 2);
            const auto name = shortBiome(key.substr(key.find('/') + 1));
            const auto when = biome.value("discoveredAt", 0LL);
            ++perDimension[dimension];
            found.emplace_back(when, name + " - " + dimensionName(dimension) + " - " + place(biome));
            events.emplace_back(when, "Discovered " + name);
        }
        for (const auto& memory : memories) {
            const auto title = memory.value("title", std::string("Memory"));
            const auto when = memory.value("createdAt", 0LL);
            saved.emplace_back(when, title + " - " + shortBiome(memory.value("biome", std::string{})) + " - " +
                dimensionName(memory.value("dimension", 0)) + " - " + place(memory));
            events.emplace_back(when, "Saved " + title);
        }
        static constexpr const char* Keys[3]{"firstNether", "firstEnd", "firstMemory"};
        static constexpr const char* Names[3]{"First Nether visit", "First End visit", "First memory"};
        int reached = 0;
        for (int i = 0; i < 3; ++i) {
            if (!milestones.contains(Keys[i])) continue;
            ++reached;
            events.emplace_back(milestones.value(Keys[i], 0LL), Names[i]);
        }
        const auto newestFirst = [](auto& list) {
            std::stable_sort(list.begin(), list.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        };
        newestFirst(events);
        newestFirst(found);
        newestFirst(saved);

        if (mSection == 0) {
            rows.push_back(mWorldName.substr(0, 40));
            rows.push_back("Biomes: " + std::to_string(found.size()) + "  (Overworld " + std::to_string(perDimension[0]) +
                ", Nether " + std::to_string(perDimension[1]) + ", End " + std::to_string(perDimension[2]) + ")");
            rows.push_back("Memories: " + std::to_string(saved.size()) + "    Milestones: " + std::to_string(reached) + "/3");
            rows.push_back("Recently:");
            for (std::size_t i = 0; i < events.size() && i < 4; ++i) rows.push_back(events[i].second);
        } else if (mSection == 1) {
            for (const auto& entry : found) rows.push_back(entry.second);
        } else if (mSection == 2) {
            for (const auto& entry : saved) rows.push_back(entry.second);
        } else if (mSection == 3) {
            for (const auto& [when, text] : events) {
                const std::time_t time = static_cast<std::time_t>(when);
                std::tm local{};
                char date[32]{};
                if (localtime_r(&time, &local)) std::strftime(date, sizeof(date), "%d %b %H:%M", &local);
                rows.push_back(std::string(date) + "  " + text);
            }
        } else {
            for (int i = 0; i < 3; ++i)
                rows.push_back(std::string(milestones.contains(Keys[i]) ? "[x] " : "[ ] ") + Names[i]);
        }
    } catch (const nlohmann::json::exception&) {
        mLines = {"Living Atlas", "A saved record is damaged"};
        return;
    }

    constexpr std::size_t PerPage = 8;
    const auto pages = std::max<std::size_t>(1, (rows.size() + PerPage - 1) / PerPage);
    const auto page = static_cast<std::size_t>(mAtlasPage) % pages;
    mLines.push_back(std::string("Living Atlas  |  ") + Sections[mSection] + "  |  page " +
                     std::to_string(page + 1) + "/" + std::to_string(pages));
    for (std::size_t i = page * PerPage; i < rows.size() && i < (page + 1) * PerPage; ++i) mLines.push_back(rows[i]);
    if (rows.empty()) mLines.push_back("This page of your journal is still blank");
}

// Buttons: 0 opens or closes the atlas, 1 changes section, 2 turns the page.
void WorldWhisperModule::registerButtons() {
    static constexpr const char* Ids[3]{"worldwhisper.atlas", "worldwhisper.section", "worldwhisper.page"};
    static constexpr const char* Names[3]{"Living Atlas", "Atlas Section", "Atlas Page"};
    static constexpr const char* Labels[3]{"ATL", "TAB", "PG"};
    for (int i = 0; i < 3; ++i) {
        mPressed[i] = false;
        const bool ok = pl::modmenu::ButtonBuilder(Ids[i], Names[i])
            .moduleId(moduleId)
            .modId(bedrocktools::core::Runtime::get().modId())
            .label(Labels[i])
            .behavior(pl::modmenu::ButtonBehavior::Toggle)
            .defaultVisible(true)
            .stylePreset(pl::modmenu::ButtonStylePreset::Accent)
            .onEvent([this, i](std::string_view, pl::modmenu::ButtonEvent event, float value) {
                if (event != pl::modmenu::ButtonEvent::StateChanged) return;
                std::lock_guard lock(mMutex);
                const bool pressed = value > 0.5f;
                if (pressed == mPressed[i]) return;
                mPressed[i] = pressed;
                if (i == 0) {
                    mAtlasVisible = !mAtlasVisible;
                } else if (i == 1) {
                    mSection = (mSection + 1) % 5;
                    mAtlasPage = 0;
                } else {
                    ++mAtlasPage;
                }
                mAtlasDirty = true;
            })
            .registerButton();
        if (!ok) worldwhisper::diag::log("button registration failed: %s", Ids[i]);
    }
}

void WorldWhisperModule::removeButtons() {
    pl::modmenu::unregisterButton("worldwhisper.atlas");
    pl::modmenu::unregisterButton("worldwhisper.section");
    pl::modmenu::unregisterButton("worldwhisper.page");
}

void WorldWhisperModule::onMenuRegistered() {
    mMenuReady = true;
    if (enabled) registerButtons();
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
    background.x = 240.0f;
    background.y = 90.0f;
    background.w = 860.0f;
    background.h = 24.0f + 34.0f * static_cast<float>(mLines.size());
    background.color = 0xF0E8D9B5U;
    commands.push_back(background);
    for (std::size_t i = 0; i < mLines.size(); ++i) {
        PLModMenu_DrawCommand text{};
        text.type = PL_DRAW_TEXT;
        text.x = 264.0f;
        text.y = 102.0f + 34.0f * static_cast<float>(i);
        text.w = 812.0f;
        text.h = 30.0f;
        text.size = i == 0 ? 26.0f : 22.0f;
        text.color = i == 0 ? 0xFF2F5D3AU : 0xFF3B2A1AU;
        text.text = mLines[i].c_str();
        commands.push_back(text);
    }
    submitDrawCommands(moduleId, commands);
}

void WorldWhisperModule::onDisable() {
    submitDrawCommands(moduleId, {});
    if (mMenuReady) removeButtons();
}

void WorldWhisperModule::onEnable() {
    mAtlasDirty = true;
    if (mMenuReady) registerButtons();
}

bool WorldWhisperModule::onMenuConfigChanged(std::string_view key, std::string_view value) {
    std::lock_guard lock(mMutex);
    if (key == "atlasVisible") {
        mAtlasVisible = value == "true";
    } else if (key == "atlasNextSectionButton") {
        ++mSection;
        mSection %= 5;
        mAtlasPage = 0;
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
