// WorldWhisper (GPL-3.0-or-later). Game reads follow BedrockTools (MIT, RadiantByte).
#include "worldwhisper.hpp"

#include "core/Diag.hpp"
#include "core/Runtime.hpp"
#include <bedrocktools/memory/Signatures.hpp>
#include <bedrocktools/sdk/world/Actor.hpp>
#include <bedrocktools/sdk/world/BlockSource.hpp>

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
}

WorldWhisperModule::WorldWhisperModule() : Module("WorldWhisper", "Remembers biomes and places in each world.") {
    masterEnabled = true;
    enabled = true;
}

void WorldWhisperModule::saveConfig(nlohmann::json& j) {
    Module::saveConfig(j);
    j["saveMemoryButton"] = false;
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
            return;
        }
        if (!event.levelId || event.levelId->empty()) return;
        mLevel = event.level;
        mWorldId = *event.levelId;
        mWorldName = event.levelName ? *event.levelName : std::string{};
        mReady = mHasLast = false;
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
        mData = {{"version", 1}, {"worldName", mWorldName},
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
        mReady = true;
    }

    const auto key = std::to_string(dimensionId) + "/" + name;
    if (mData["biomes"].contains(key)) return;
    mData["biomes"][key] = {{"x", block[0]}, {"y", block[1]}, {"z", block[2]},
                            {"discoveredAt", static_cast<long long>(std::time(nullptr))}};
    if (write()) worldwhisper::diag::log("new biome: %s (%d %d %d)", key.c_str(), block[0], block[1], block[2]);
    else mData["biomes"].erase(key);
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

bool WorldWhisperModule::onMenuConfigChanged(std::string_view key, std::string_view) {
    if (key != "saveMemoryButton") return false;
    std::lock_guard lock(mMutex);
    if (!mReady || !mHasLast) {
        worldwhisper::diag::log("memory not saved: join a local world first");
        return true;
    }
    auto& memories = mData["memories"];
    const auto title = "Memory " + std::to_string(memories.size() + 1);
    memories.push_back({{"title", title}, {"dimension", mLast.dimension}, {"biome", mLast.biome},
                        {"x", mLast.x}, {"y", mLast.y}, {"z", mLast.z},
                        {"createdAt", static_cast<long long>(std::time(nullptr))}});
    if (write()) worldwhisper::diag::log("saved %s", title.c_str());
    else memories.erase(memories.size() - 1);
    return true;
}
