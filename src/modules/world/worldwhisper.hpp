#pragma once

#include "diary_ui.hpp"
#include "launcher_abi.hpp"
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
    void buildModel();
    void saveEntry();
    void toggleStar();
    void deleteEntry();
    void connectLauncher();
    bool onTouch(int action, int pointer, float x, float y);
    bool onKey(int code, bool down);
    bool onText(const std::string& text);
    static bool touchThunk(int action, int pointer, float x, float y);
    static bool keyThunk(int code, unsigned unicode, bool down);
    static bool textThunk(const char* text, std::size_t size);
    void hide();
    void render();

    std::mutex mMutex;
    bool mRecordServers = false;
    bool mOnServer = false;  // mWorldId is a server slot, not a level id
    int mServerSlot = 1;
    void leaveWorld();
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
    worldwhisper::diary::State mView;
    worldwhisper::diary::Model mModel;
    worldwhisper::diary::Screen mScreen;
    worldwhisper::diary::Gesture mGesture;
    worldwhisper::diary::Place mBook{0.5f, 0.5f};
    worldwhisper::diary::Place mButton{0.95f, 0.45f};
    worldwhisper::launcher::Api mApi;
    std::vector<worldwhisper::launcher::DrawCommand> mCommands;
    float mScreenW = 0, mScreenH = 0;
    bool mShown = false;  // something of ours is on screen
    bool mImages = false;
    long long mLastTickMs = 0;
    int mSettled = 0;
    int mSeenDimension = -1;
    std::string mSeenBiome;
};
