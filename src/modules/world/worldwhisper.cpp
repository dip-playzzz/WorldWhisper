// WorldWhisper (GPL-3.0-or-later). Game reads follow BedrockTools (MIT, RadiantByte).
#include "worldwhisper.hpp"

#include "core/Diag.hpp"
#include "config/ConfigManager.hpp"
#include "core/Runtime.hpp"
#include "modules/ModuleRegistry.hpp"
#include <bedrocktools/memory/Signatures.hpp>
#include <bedrocktools/sdk/world/Actor.hpp>
#include <bedrocktools/sdk/world/BlockSource.hpp>

#include <EGL/egl.h>
#include <dlfcn.h>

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
namespace diary = worldwhisper::diary;

WorldWhisperModule* gModule = nullptr;

// The launcher's package name: the process name without its ":minecraft" suffix.
std::string packageName() {
    std::ifstream input("/proc/self/cmdline");
    std::string name;
    std::getline(input, name, '\0');
    return name.substr(0, name.find(':'));
}

// Same layout as libpreloader's input table (checked against LeviTunes).
struct InputInterface {
    void (*registerTouchCallback)(bool (*)(int, int, float, float));
};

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
    j["deleteMemoryNumber"] = mDeleteNumber;
    j["deleteMemoryButton"] = false;
    j["diaryBookX"] = mBook.x;
    j["diaryBookY"] = mBook.y;
    j["diaryButtonX"] = mButton.x;
    j["diaryButtonY"] = mButton.y;
}

void WorldWhisperModule::loadConfig(const nlohmann::json& j) {
    Module::loadConfig(j);
    std::lock_guard lock(mMutex);
    if (j.contains("atlasVisible") && j["atlasVisible"].is_boolean()) mAtlasVisible = j["atlasVisible"].get<bool>();
    if (j.contains("deleteMemoryNumber") && j["deleteMemoryNumber"].is_number_integer())
        mDeleteNumber = j["deleteMemoryNumber"].get<int>();
    const auto position = [&j](const char* key, float& value) {
        if (j.contains(key) && j[key].is_number()) value = std::clamp(j[key].get<float>(), 0.0f, 1.0f);
    };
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
    registerTouch();
    using namespace bedrocktools::events;
    bus().subscribe<LevelStateEvent>([this](auto& event) {
        std::lock_guard lock(mMutex);
        if (event.phase == LevelPhase::Destroyed) {
            if (event.level != mLevel) return;
            mLevel = nullptr;
            mWorldId.clear();
            mReady = mHasLast = mFailed = false;
            mSeenDimension = -1;
            mAtlasDirty = true;
            return;
        }
        if (!event.levelId || event.levelId->empty()) return;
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
    if (!mReady) {
        mLines = {"Living Atlas", "", mFailed ? mProblem : std::string("Your journal is not ready yet")};
        return;
    }
    static constexpr const char* Sections[5]{"Overview", "Biomes", "Memories", "Timeline", "Milestones"};
    std::vector<std::string> rows;
    const auto addEntry = [&rows](const std::string& entry) {
        const auto split = entry.find('\n');
        rows.push_back(entry.substr(0, split));
        rows.push_back(entry.substr(split + 1));
    };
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
            found.emplace_back(when, name + "\n" + dimensionName(dimension) + "  " + place(biome));
            events.emplace_back(when, "Discovered " + name);
        }
        for (const auto& memory : memories) {
            const auto title = memory.value("title", std::string("Memory"));
            const auto when = memory.value("createdAt", 0LL);
            saved.emplace_back(when, title + " - " + shortBiome(memory.value("biome", std::string{})) + "\n" +
                dimensionName(memory.value("dimension", 0)) + "  " + place(memory));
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
            rows.push_back("Biomes: " + std::to_string(found.size()));
            rows.push_back("Overworld " + std::to_string(perDimension[0]) + ", Nether " +
                std::to_string(perDimension[1]) + ", End " + std::to_string(perDimension[2]));
            rows.push_back("Memories: " + std::to_string(saved.size()));
            rows.push_back("Milestones: " + std::to_string(reached) + "/3");
            rows.push_back(mInMedia ? "Saved in Android/media" : "Saved in the private folder");
            rows.push_back("Recently:");
            for (std::size_t i = 0; i < events.size() && i < 4; ++i) rows.push_back(events[i].second);
        } else if (mSection == 1) {
            for (const auto& entry : found) addEntry(entry.second);
        } else if (mSection == 2) {
            for (const auto& entry : saved) addEntry(entry.second);
        } else if (mSection == 3) {
            for (const auto& [when, text] : events) {
                const std::time_t time = static_cast<std::time_t>(when);
                std::tm local{};
                char date[32]{};
                if (localtime_r(&time, &local)) std::strftime(date, sizeof(date), "%d %b %H:%M", &local);
                rows.push_back(date);
                rows.push_back(text);
            }
        } else {
            for (int i = 0; i < 3; ++i)
                rows.push_back(std::string(milestones.contains(Keys[i]) ? "[x] " : "[ ] ") + Names[i]);
        }
    } catch (const nlohmann::json::exception&) {
        mLines = {"Living Atlas", "", "A saved record is damaged"};
        return;
    }

    // mLines: title, page number, then up to 20 rows (10 on each page of the book).
    constexpr std::size_t PerSpread = 20;
    const int pages = static_cast<int>(std::max<std::size_t>(1, (rows.size() + PerSpread - 1) / PerSpread));
    mAtlasPage = ((mAtlasPage % pages) + pages) % pages;
    mLines.push_back(std::string("Living Atlas - ") + Sections[mSection]);
    mLines.push_back(std::to_string(mAtlasPage + 1) + "/" + std::to_string(pages));
    const auto first = static_cast<std::size_t>(mAtlasPage) * PerSpread;
    for (std::size_t i = first; i < rows.size() && i < first + PerSpread; ++i) mLines.push_back(rows[i]);
    if (rows.empty()) mLines.push_back("This page is still blank");
}

void WorldWhisperModule::registerTouch() {
    gModule = this;
    void* preloader = dlopen("libpreloader.so", RTLD_NOW);
    using GetInput = InputInterface* (*)();
    const auto getInput = preloader ? reinterpret_cast<GetInput>(dlsym(preloader, "GetPreloaderInput")) : nullptr;
    const auto input = getInput ? getInput() : nullptr;
    if (input && input->registerTouchCallback) input->registerTouchCallback(&WorldWhisperModule::touchThunk);
    else worldwhisper::diag::log("touch input unavailable: the diary button will not respond");
}

bool WorldWhisperModule::touchThunk(int action, int pointer, float x, float y) {
    return gModule && gModule->onTouch(action, pointer, x, y);
}

bool WorldWhisperModule::onTouch(int action, int pointer, float x, float y) {
    diary::Result result;
    {
        std::lock_guard lock(mMutex);
        if (!enabled || !mShown) {
            mGesture.reset();
            return false;
        }
        result = mGesture.handle(action, pointer, x, y, mScreenW, mScreenH, mAtlasVisible, mBook, mButton);
        if (result.action == diary::Action::Toggle) {
            mAtlasVisible = !mAtlasVisible;
        } else if (result.action == diary::Action::Prev) {
            --mAtlasPage;
        } else if (result.action == diary::Action::Next) {
            ++mAtlasPage;
        } else if (result.action == diary::Action::Tab) {
            mSection = result.tab;
            mAtlasPage = 0;
        }
        if (result.redraw) mAtlasDirty = true;
    }
    if (result.save || result.action == diary::Action::Toggle) bedrocktools::config::ConfigManager::get().save();
    return result.consume;
}

// Caller holds mMutex.
void WorldWhisperModule::draw() {
    mCommands.clear();
    const auto add = [this](auto type, const diary::Rect& r, std::uint32_t color) -> PLModMenu_DrawCommand& {
        PLModMenu_DrawCommand command{};
        command.type = type;
        command.x = r.x;
        command.y = r.y;
        command.w = r.w;
        command.h = r.h;
        command.color = color;
        mCommands.push_back(command);
        return mCommands.back();
    };
    const auto fill = [&](const diary::Rect& r, std::uint32_t color) { add(PL_DRAW_RECT_FILLED, r, color); };
    // Strings stay alive in mLines or are literals until the next rebuild.
    const auto text = [&](const diary::Rect& r, const char* value, float size, std::uint32_t color) {
        auto& command = add(PL_DRAW_TEXT, r, color);
        command.size = size;
        command.text = value;
    };
    constexpr std::uint32_t Leather = 0xFF5A3620U, Parchment = 0xF8E8D9B5U, Ink = 0xFF3B2A1AU,
                            Green = 0xFF2F5D3AU, Light = 0xFFF3E6C4U;

    if (mAtlasVisible && !mLines.empty()) {
        const auto l = diary::layout(mScreenW, mScreenH, mBook);
        const float s = l.scale;
        static constexpr const char* TabNames[diary::Tabs]{"Overview", "Biomes", "Memories", "Timeline", "Milestones"};
        for (int i = 0; i < diary::Tabs; ++i) {
            const auto& tab = l.tab[i];
            fill(tab, i == mSection ? Parchment : Leather);
            text({tab.x + 12 * s, tab.y + 24 * s, tab.w - 16 * s, 26 * s}, TabNames[i], 22 * s,
                 i == mSection ? Green : Light);
        }
        fill(l.cover, Leather);
        fill(l.left, Parchment);
        fill(l.right, Parchment);
        text({l.header.x + 20 * s, l.header.y + 18 * s, 700 * s, 32 * s}, mLines[0].c_str(), 28 * s, Light);
        if (mLines.size() > 1)
            text({l.header.x + 800 * s, l.header.y + 20 * s, 80 * s, 28 * s}, mLines[1].c_str(), 22 * s, Light);
        for (std::size_t i = 2; i < mLines.size(); ++i) {
            const auto row = i - 2;
            const auto& page = row < 10 ? l.left : l.right;
            text({page.x + 18 * s, page.y + (18 + 45.0f * static_cast<float>(row % 10)) * s, page.w - 36 * s, 30 * s},
                 mLines[i].c_str(), 21 * s, Ink);
        }
        fill(l.prev, Leather);
        fill(l.next, Leather);
        text({l.prev.x + 28 * s, l.prev.y + 24 * s, 40 * s, 44 * s}, "<", 40 * s, Light);
        text({l.next.x + 28 * s, l.next.y + 24 * s, 40 * s, 44 * s}, ">", 40 * s, Light);
    }

    // Book icon made of plain rectangles: closed book, or open pages while the diary is up.
    const auto b = diary::button(mScreenW, mScreenH, mButton);
    const auto part = [&](float x, float y, float w, float h, std::uint32_t color) {
        fill({b.x + b.w * x, b.y + b.h * y, b.w * w, b.h * h}, color);
    };
    constexpr std::uint32_t Spine = 0xFF3E2414U, Cover = 0xFF7A4A2AU, Edge = 0xFFBFAE87U;
    part(0.0f, 0.0f, 1.0f, 1.0f, 0x99000000U);
    if (mAtlasVisible) {
        part(0.08f, 0.22f, 0.84f, 0.60f, Cover);
        part(0.13f, 0.18f, 0.35f, 0.56f, Parchment);
        part(0.52f, 0.18f, 0.35f, 0.56f, Parchment);
        part(0.48f, 0.22f, 0.04f, 0.56f, Spine);
        for (int i = 0; i < 3; ++i) {
            part(0.18f, 0.29f + 0.12f * static_cast<float>(i), 0.25f, 0.04f, Edge);
            part(0.57f, 0.29f + 0.12f * static_cast<float>(i), 0.25f, 0.04f, Edge);
        }
        part(0.64f, 0.72f, 0.09f, 0.18f, 0xFFC9A25AU);
    } else {
        part(0.22f, 0.14f, 0.60f, 0.74f, Spine);
        part(0.25f, 0.17f, 0.54f, 0.68f, Parchment);
        part(0.19f, 0.11f, 0.57f, 0.67f, Cover);
        part(0.19f, 0.11f, 0.11f, 0.67f, Spine);
        part(0.58f, 0.11f, 0.09f, 0.34f, 0xFFC9A25AU);
    }
}

void WorldWhisperModule::onFrame() {
    EGLint width = 0, height = 0;
    const auto display = eglGetCurrentDisplay();
    const auto surface = eglGetCurrentSurface(EGL_DRAW);
    eglQuerySurface(display, surface, EGL_WIDTH, &width);
    eglQuerySurface(display, surface, EGL_HEIGHT, &height);

    std::lock_guard lock(mMutex);
    // Only inside a world, and out of the way of the inventory and chat.
    if (mWorldId.empty() || width <= 0 || height <= 0 || ModuleRegistry::get().keybindBlocked()) {
        if (mShown) submitDrawCommands(moduleId, {});
        mShown = false;
        mGesture.reset();
        return;
    }
    const bool resized = mScreenW != static_cast<float>(width) || mScreenH != static_cast<float>(height);
    mScreenW = static_cast<float>(width);
    mScreenH = static_cast<float>(height);
    if (mAtlasDirty || resized || !mShown) {
        mCommands.clear();
        buildAtlas();
        const float room = 393 * diary::layout(mScreenW, mScreenH, mBook).scale;
        const float size = 21 * diary::layout(mScreenW, mScreenH, mBook).scale;
        for (std::size_t i = 2; i < mLines.size(); ++i) mLines[i] = diary::fit(mLines[i], room, size);
        draw();
        mAtlasDirty = false;
        mShown = true;
    }
    submitDrawCommands(moduleId, mCommands);
}

void WorldWhisperModule::onDisable() {
    std::lock_guard lock(mMutex);
    mGesture.reset();
    mShown = false;
    submitDrawCommands(moduleId, {});
}

void WorldWhisperModule::onEnable() {
    mAtlasDirty = true;
}

bool WorldWhisperModule::onMenuConfigChanged(std::string_view key, std::string_view value) {
    std::lock_guard lock(mMutex);
    if (key == "atlasVisible") {
        mAtlasVisible = value == "true";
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
