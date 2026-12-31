#pragma once

#include "modules/Module.hpp"
#include <bedrocktools/events/EventBus.hpp>
#include <mutex>
#include <string>

class WorldWhisperModule : public Module {
public:
    WorldWhisperModule();
    void onInit() override;
    bool onMenuConfigChanged(std::string_view key, std::string_view value) override;
    void saveConfig(nlohmann::json& j) override;

private:
    struct Snapshot {
        int x = 0, y = 0, z = 0;
        int dimension = -1;
        std::string biome;
    };

    void onTick(void* player);
    bool write();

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
};
