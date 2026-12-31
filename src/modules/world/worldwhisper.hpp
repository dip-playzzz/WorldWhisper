#pragma once

#include "diary_layout.hpp"
#include "diary_storage.hpp"
#include "modules/Module.hpp"
#include "modules/ModuleRegistry.hpp"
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
    bool showInLegacyMenu(std::string_view key) const override;

private:
    struct Snapshot {
        int x = 0, y = 0, z = 0;
        int dimension = -1;
        std::string biome;
    };

    void onTick(void* player);
    bool write();
    void upgrade();
    void openSave();
    bool addMilestone(const char* key, long long when);
    void saveMemory();
    void deleteMemory();
    void buildAtlas();
    void registerTouch();
    bool onTouch(int action, int pointer, float x, float y);
    static bool touchThunk(int action, int pointer, float x, float y);
    void draw();

    std::mutex mMutex;
    std::string mWorldId;
    std::string mWorldName;
    void* mLevel = nullptr;
    std::string mFile;
    nlohmann::json mData;
    Snapshot mLast;
    bool mHasLast = false;
    bool mReady = false;
    bool mFailed = false;  // this world's save cannot be used; do not retry every second
    bool mInMedia = false;
    std::string mProblem;
    unsigned mTicks = 0;
    bool mAtlasVisible = false;
    std::atomic<bool> mAtlasDirty = true;
    int mAtlasPage = 0;
    int mDeleteNumber = 0;
    std::vector<std::string> mLines;
    worldwhisper::diary::Gesture mGesture;
    worldwhisper::diary::Place mBook{0.5f, 0.5f};
    worldwhisper::diary::Place mButton{0.95f, 0.45f};
    std::vector<PLModMenu_DrawCommand> mCommands;
    float mScreenW = 0, mScreenH = 0;
    bool mShown = false;  // something of ours is on screen
    int mSection = 0;
    int mSettled = 0;
    int mSeenDimension = -1;
    std::string mSeenBiome;
};
