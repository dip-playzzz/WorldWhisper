#pragma once

#include "modules/Module.hpp"
#include <bedrocktools/events/EventBus.hpp>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>

class WorldWhisperModule : public Module {
public:
    WorldWhisperModule();
    void onInit() override;
    bool onMenuConfigChanged(std::string_view key, std::string_view value) override;
    void saveConfig(nlohmann::json& j) override;
    void loadConfig(const nlohmann::json& j) override;
    void onFrame() override;
    void onEnable() override;
    void onDisable() override;
    void onMenuRegistered() override;

private:
    struct Snapshot {
        int x = 0, y = 0, z = 0;
        int dimension = -1;
        std::string biome;
    };

    void onTick(void* player);
    bool write();
    void upgrade();
    bool addMilestone(const char* key, long long when);
    void saveMemory();
    void deleteMemory();
    void buildAtlas();
    void registerButtons();
    void removeButtons();

    std::mutex mMutex;
    std::string mWorldId;
    std::string mWorldName;
    void* mLevel = nullptr;
    std::string mFile;
    nlohmann::json mData;
    Snapshot mLast;
    bool mHasLast = false;
    bool mReady = false;
    unsigned mTicks = 0;
    bool mAtlasVisible = false;
    std::atomic<bool> mAtlasDirty = true;
    int mAtlasPage = 0;
    int mDeleteNumber = 0;
    std::vector<std::string> mLines;
    bool mMenuReady = false;
    bool mPressed[3]{};
    int mSection = 0;
    int mSettled = 0;
    int mSeenDimension = -1;
    std::string mSeenBiome;
};
