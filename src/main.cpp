#include <Geode/Geode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

using namespace geode::prelude;

namespace MacroRecorder {
    struct MacroInput {
        int tick = 0;
        int button = 1;
        bool push = false;
        bool player2 = false;
        int frameFix = 0;
    };

    enum class Mode { Idle, Record, Playback };

    static std::vector<MacroInput> s_inputs;
    static Mode s_mode = Mode::Idle;
    static int s_currentTick = 0;
    static size_t s_playbackIndex = 0;
    static bool s_injectedInput = false;

    // Practice-mode recording rollback point. The event count is the exact
    // vector boundary immediately after the most recently placed checkpoint.
    static bool s_hasPracticeCheckpoint = false;
    static size_t s_checkpointEventCount = 0;
    static int s_checkpointTick = 0;

    static bool s_overlayVisible = true;
    static PlayLayer* s_playLayer = nullptr;
    static CCMenu* s_overlayMenu = nullptr;
    static CCLabelBMFont* s_statusLabel = nullptr;
    static CCLayerColor* s_fllPanel = nullptr;
    static CCLabelBMFont* s_contentLabel = nullptr;
    static CCMenu* s_tabMenu = nullptr;
    static int s_activeTab = 0;
    static std::string s_status = "Ready";

    // Death-recovery state. A candidate is accepted if it survives 240
    // simulation ticks after the adjusted click. Failed candidates are retried.
    static bool s_recoveryEnabled = true;
    static bool s_recoveryPending = false;
    static bool s_recoveryTesting = false;
    static std::vector<MacroInput> s_recoveryBase;
    static size_t s_recoveryEventIndex = 0;
    static int s_recoveryAttempt = 0;
    static int s_recoveryTargetTick = 0;
    static int s_lastRecoveredClickTick = -1;
    static bool s_manualAnalysis = false;

    constexpr int kTicksPerSecond = 240;
    constexpr int kSurvivalTicks = 240;
    constexpr int kMaxFixOffset = 30;

    static std::string macroPath() {
        return (Mod::get()->getSaveDir() / "macro.fll").string();
    }

    static int effectiveTick(MacroInput const& event) {
        return std::max(0, event.tick + event.frameFix);
    }

    static const char* modeName() {
        switch (s_mode) {
            case Mode::Idle: return "Idle";
            case Mode::Record: return "Record";
            case Mode::Playback: return "Playback";
        }
        return "Idle";
    }

    static void refreshStatus() {
        if (!s_statusLabel) return;
        std::string value = std::string(modeName()) + " | " + s_status;
        if (s_recoveryTesting) {
            value = "Frame-fix test " + std::to_string(s_recoveryAttempt)
                + "/60 | " + s_status;
        }
        s_statusLabel->setString(value.c_str());
    }

    static void setStatus(std::string const& value) {
        s_status = value;
        log::info("[FLL Macro] {}", value);
        refreshStatus();
    }

    static void resetTickState() {
        s_currentTick = 0;
        s_playbackIndex = 0;
    }

    static void setOverlayVisible(bool visible) {
        s_overlayVisible = visible;
        if (s_overlayMenu) s_overlayMenu->setVisible(visible);
        if (s_fllPanel) s_fllPanel->setVisible(visible);
    }

    // .fll is a simple, editable text format:
    // FLL_MACRO 1
    // TICK_RATE 240
    // EVENT <tick> <button> <push:0|1> <player2:0|1> <frameFix>
    static bool saveMacro() {
        std::ofstream file(macroPath(), std::ios::binary);
        if (!file) {
            setStatus("Save failed: cannot write macro.fll");
            return false;
        }

        file << "FLL_MACRO 1\n";
        file << "TICK_RATE 240\n";
        file << "# EVENT tick button push player2 frameFix\n";
        for (auto const& event : s_inputs) {
            file << "EVENT "
                 << event.tick << ' '
                 << event.button << ' '
                 << (event.push ? 1 : 0) << ' '
                 << (event.player2 ? 1 : 0) << ' '
                 << event.frameFix << '\n';
        }

        file.close();
        if (!file) {
            setStatus("Save failed: file write error");
            return false;
        }

        setStatus("Saved " + std::to_string(s_inputs.size()) + " events to macro.fll");
        return true;
    }

    static bool loadMacro() {
        std::ifstream file(macroPath(), std::ios::binary);
        if (!file) {
            setStatus("Load failed: macro.fll not found");
            return false;
        }

        std::vector<MacroInput> loaded;
        std::string line;
        bool validHeader = false;
        while (std::getline(file, line)) {
            if (line.empty() || line[0] == '#') continue;

            std::istringstream row(line);
            std::string kind;
            row >> kind;

            if (kind == "FLL_MACRO") {
                int version = 0;
                row >> version;
                validHeader = (version == 1);
            } else if (kind == "EVENT") {
                MacroInput event;
                int push = 0;
                int player2 = 0;
                if (!(row >> event.tick >> event.button >> push >> player2 >> event.frameFix)) {
                    setStatus("Load failed: malformed EVENT row");
                    return false;
                }
                if (event.tick < 0 || (push != 0 && push != 1)
                    || (player2 != 0 && player2 != 1)
                    || event.frameFix < -240 || event.frameFix > 240) {
                    setStatus("Load failed: invalid event values");
                    return false;
                }
                event.push = push != 0;
                event.player2 = player2 != 0;
                loaded.push_back(event);
            }
        }

        if (!validHeader) {
            setStatus("Load failed: unsupported .fll header/version");
            return false;
        }

        std::stable_sort(loaded.begin(), loaded.end(),
            [](MacroInput const& a, MacroInput const& b) {
                return effectiveTick(a) < effectiveTick(b);
            });

        s_inputs = std::move(loaded);
        s_mode = Mode::Idle;
        s_hasPracticeCheckpoint = false;
        s_checkpointEventCount = 0;
        s_checkpointTick = 0;
        resetTickState();
        setStatus("Loaded " + std::to_string(s_inputs.size()) + " events from .fll");
        return true;
    }

    static int findLastClickIndex(std::vector<MacroInput> const& events, int atTick) {
        for (int i = static_cast<int>(events.size()) - 1; i >= 0; --i) {
            auto const& event = events[static_cast<size_t>(i)];
            if (event.push && !event.player2 && event.button == 1
                && effectiveTick(event) <= atTick) {
                return i;
            }
        }
        return -1;
    }

    static void applyManualFrameFix(int amount) {
        if (s_mode == Mode::Record) {
            setStatus("Stop recording before editing a frame fix");
            return;
        }
        int index = findLastClickIndex(s_inputs, 1000000000);
        if (index < 0) {
            setStatus("No player-1 click to frame-fix");
            return;
        }
        auto& event = s_inputs[static_cast<size_t>(index)];
        event.frameFix = std::clamp(event.frameFix + amount, -kMaxFixOffset, kMaxFixOffset);
        int newFix = event.frameFix;
        std::stable_sort(s_inputs.begin(), s_inputs.end(),
            [](MacroInput const& a, MacroInput const& b) {
                return effectiveTick(a) < effectiveTick(b);
            });
        saveMacro();
        setStatus("Last click frame fix: " + std::to_string(newFix)
            + " ticks (" + (newFix >= 0 ? "+" : "")
            + std::to_string(newFix) + ")");
        resetTickState();
    }

    static void cycleMode() {
        if (s_recoveryTesting || s_recoveryPending) {
            setStatus("Wait for frame-fix recovery to finish");
            return;
        }

        if (s_mode == Mode::Idle) {
            s_mode = Mode::Record;
            s_inputs.clear();
            resetTickState();
            s_hasPracticeCheckpoint = false;
            s_checkpointEventCount = 0;
            s_checkpointTick = 0;
            setStatus("Recording from level start");
        } else if (s_mode == Mode::Record) {
            s_mode = Mode::Playback;
            resetTickState();
            setStatus("Playback ready - restart level");
        } else {
            s_mode = Mode::Idle;
            resetTickState();
            setStatus("Idle");
        }
        refreshStatus();
    }

    static void addButton(CCMenu* menu, char const* caption, CCObject* target,
        SEL_MenuHandler selector, float x, float y, int width = 58) {
        auto sprite = ButtonSprite::create(
            caption, width, true, "goldFont.fnt",
            "GJ_button_01.png", 30.f, 0.62f
        );
        auto item = CCMenuItemSpriteExtra::create(sprite, target, selector);
        item->setPosition({x, y});
        menu->addChild(item);
    }

    static int candidateOffsetForAttempt(int attempt) {
        // Search symmetric offsets: -1,+1,-2,+2,...,-30,+30.
        int magnitude = (attempt + 1) / 2;
        return (attempt % 2 == 1) ? -magnitude : magnitude;
    }

    static void stopRecovery(bool restoreBase, std::string const& message) {
        if (restoreBase && !s_recoveryBase.empty()) s_inputs = s_recoveryBase;
        s_recoveryPending = false;
        s_recoveryTesting = false;
        s_recoveryBase.clear();
        s_manualAnalysis = false;
        s_mode = Mode::Playback;
        resetTickState();
        setStatus(message);
    }

    static void startNextRecoveryAttempt(PlayLayer* layer) {
        if (!layer || s_recoveryBase.empty()) {
            stopRecovery(true, "Frame-fix recovery stopped");
            return;
        }

        if (s_recoveryAttempt >= kMaxFixOffset * 2) {
            stopRecovery(true, "No working frame fix found within +/-30 ticks");
            return;
        }

        ++s_recoveryAttempt;
        int offset = candidateOffsetForAttempt(s_recoveryAttempt);
        s_inputs = s_recoveryBase;

        auto& target = s_inputs[s_recoveryEventIndex];
        int targetOriginalTick = target.tick;
        target.frameFix = std::clamp(target.frameFix + offset, -kMaxFixOffset, kMaxFixOffset);
        int targetFix = target.frameFix;
        s_recoveryTargetTick = effectiveTick(target) + kSurvivalTicks;

        std::stable_sort(s_inputs.begin(), s_inputs.end(),
            [](MacroInput const& a, MacroInput const& b) {
                return effectiveTick(a) < effectiveTick(b);
            });

        // Re-find the shifted click after sorting, using its original tick and
        // new frameFix so the success/death bookkeeping follows the right event.
        s_recoveryEventIndex = s_inputs.size();
        for (size_t i = 0; i < s_inputs.size(); ++i) {
            auto const& candidate = s_inputs[i];
            if (candidate.tick == targetOriginalTick && candidate.frameFix == targetFix
                && candidate.push && !candidate.player2 && candidate.button == 1) {
                s_recoveryEventIndex = i;
                break;
            }
        }
        if (s_recoveryEventIndex >= s_inputs.size()) {
            stopRecovery(true, "Recovery stopped: shifted click could not be found");
            return;
        }

        s_recoveryTesting = true;
        s_recoveryPending = false;
        resetTickState();
        setStatus("Testing click offset " + std::to_string(offset));
        layer->resetLevel();
    }

    static void beginRecovery(PlayLayer* layer, bool manual) {
        if (!layer) {
            setStatus("No active level");
            return;
        }
        if (s_recoveryTesting || s_recoveryPending) {
            setStatus("Frame-fix recovery already running");
            return;
        }

        int clickIndex = findLastClickIndex(
            s_inputs, manual ? 1000000000 : s_currentTick
        );
        if (clickIndex < 0) {
            setStatus("No player-1 click found in macro");
            return;
        }
        if (!manual && s_inputs[static_cast<size_t>(clickIndex)].tick == s_lastRecoveredClickTick) {
            setStatus("Last click already has a tested frame fix");
            return;
        }

        s_recoveryBase = s_inputs;
        s_recoveryEventIndex = static_cast<size_t>(clickIndex);
        s_recoveryAttempt = 0;
        s_manualAnalysis = manual;
        s_mode = Mode::Playback;
        startNextRecoveryAttempt(layer);
    }

    static void cancelRecovery() {
        if (!s_recoveryTesting && !s_recoveryPending) {
            setStatus("No recovery running");
            return;
        }
        stopRecovery(true, "Frame-fix recovery cancelled");
    }

    static std::string tabText(int tab) {
        switch (tab) {
            case 0:
                return "DASHBOARD\nMode: " + std::string(modeName())
                    + "\nSelected macro: macro.fll"
                    + "\nRecorded inputs: " + std::to_string(s_inputs.size())
                    + "\nCurrent tick: " + std::to_string(s_currentTick)
                    + "\nPlayback: " + (s_mode == Mode::Playback ? "Ready / active" : "Stopped")
                    + "\nStart position: restart from level StartPos";
            case 1:
                return "MACROS\nmacro.fll (default file)"
                    + std::string("\nInputs: ") + std::to_string(s_inputs.size())
                    + "\nFormat: FLL_MACRO 1"
                    + "\nUse Save / Load to manage the current macro."
                    + "\nMulti-file browser and import/export: pending";
            case 2:
                return "FRAME WINDOW\nLive timing data is not currently sampled."
                    "\nANALYSE tests the latest player-1 click using offsets"
                    "\nfrom -30 to +30 ticks."
                    "\nA candidate is accepted after 240 simulation ticks"
                    "\nwithout death; this is not collision-proof verification.";
            case 3:
                return "EDITOR\nLoaded inputs: " + std::to_string(s_inputs.size())
                    + "\nFix - / Fix + adjust the latest player-1 press."
                    "\nPer-event timeline, bookmarks, notes and ghost replay"
                    "\nare not implemented yet.";
            case 4:
                return "SETTINGS\nAutomatic recovery: " + std::string(s_recoveryEnabled ? "ON" : "OFF")
                    + "\nCheckpoint rollback: active while recording in Practice Mode"
                    "\nSpeed Hack, TPS, bells and persistent preferences"
                    "\nare not implemented yet.";
            case 5:
                return "ABOUT\nFLL Macro Recorder"
                    "\nVersion 1.3.4"
                    "\nGeometry Dash 2.2091 | Geode 6.1.0 (Android64)"
                    "\nCustom FLL macro format, 240 ticks per second."
                    "\nRecovery is death-based and has known limitations.";
        }
        return "FLL Macro Recorder";
    }

    static void refreshTab() {
        if (!s_contentLabel) return;
        auto value = tabText(s_activeTab);
        s_contentLabel->setString(value.c_str());
    }

    static void onCandidateSurvived() {
        if (!s_recoveryTesting || s_recoveryEventIndex >= s_inputs.size()) return;

        s_recoveryTesting = false;
        s_recoveryPending = false;
        s_lastRecoveredClickTick = s_inputs[s_recoveryEventIndex].tick;
        saveMacro();
        s_recoveryBase.clear();
        s_manualAnalysis = false;
        setStatus("Frame fix accepted and saved to macro.fll");
    }

    static void onPlayerDeath() {
        if (s_recoveryTesting) {
            s_recoveryPending = true;
            return;
        }
        if (s_mode == Mode::Playback && s_recoveryEnabled) {
            s_recoveryPending = true;
        }
    }
}

class $modify(MacroGameLayer, GJBaseGameLayer) {
    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        using namespace MacroRecorder;

        if (this == static_cast<GJBaseGameLayer*>(s_playLayer) && s_mode == Mode::Playback && !s_injectedInput) {
            while (s_playbackIndex < s_inputs.size()
                && effectiveTick(s_inputs[s_playbackIndex]) <= s_currentTick) {
                auto const event = s_inputs[s_playbackIndex++];
                s_injectedInput = true;
                this->handleButton(event.push, event.button, !event.player2);
                s_injectedInput = false;
            }
        }

        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);

        if (this == static_cast<GJBaseGameLayer*>(s_playLayer)) {
            ++s_currentTick;
            if (s_recoveryTesting && s_currentTick >= s_recoveryTargetTick) {
                onCandidateSurvived();
            }
        }
    }

    void handleButton(bool down, int button, bool isPlayer1) {
        using namespace MacroRecorder;

        if (this == static_cast<GJBaseGameLayer*>(s_playLayer) && s_mode == Mode::Playback && !s_injectedInput) {
            return; // Ignore physical input during deterministic playback.
        }
        if (this == static_cast<GJBaseGameLayer*>(s_playLayer) && s_mode == Mode::Record && !s_injectedInput) {
            s_inputs.push_back({s_currentTick, button, down, !isPlayer1, 0});
        }

        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }
};

class $modify(MacroPlayLayer, PlayLayer) {
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        if (!PlayLayer::init(level, dontCreateObjects)) return false;

        using namespace MacroRecorder;
        s_playLayer = this;
        resetTickState();

        auto winSize = CCDirector::get()->getWinSize();
        auto panelWidth = std::min(910.f, winSize.width - 56.f);
        auto panelHeight = std::min(584.f, winSize.height - 56.f);
        panelWidth = std::max(300.f, panelWidth);
        panelHeight = std::max(220.f, panelHeight);
        auto panel = CCLayerColor::create(ccc4(10, 19, 39, 242), panelWidth, panelHeight);
        panel->setPosition({28.f, winSize.height - panelHeight - 28.f});
        panel->setZOrder(1000);
        panel->setID("fll-macro-panel");
        this->addChild(panel);

        auto header = CCLabelBMFont::create("FLL MACRO RECORDER", "goldFont.fnt");
        header->setScale(0.72f);
        header->setAnchorPoint({0.f, 0.5f});
        header->setPosition({24.f, panelHeight - 30.f});
        panel->addChild(header);

        auto logoPath = (Mod::get()->getResourcesDir() / "fll-logo.png").string();
        if (auto* logo = CCSprite::create(logoPath.c_str())) {
            logo->setPosition({panelWidth - 42.f, panelHeight - 30.f});
            logo->setScale(0.065f);
            panel->addChild(logo);
        }

        auto tabs = CCMenu::create();
        tabs->setPosition({panelWidth * 0.5f, panelHeight - 76.f});
        const char* tabNames[] = {"HOME", "MACROS", "WINDOW", "EDITOR", "SETTINGS", "ABOUT"};
        float tabSpacing = (panelWidth - 48.f) / 6.f;
        for (int i = 0; i < 6; ++i) {
            auto sprite = ButtonSprite::create(tabNames[i], 104, true, "goldFont.fnt",
                "GJ_button_01.png", 30.f, 0.52f);
            auto item = CCMenuItemSpriteExtra::create(sprite, this,
                menu_selector(MacroPlayLayer::onFllTab));
            item->setTag(i);
            item->setPosition({-panelWidth * 0.5f + 24.f + tabSpacing * (i + 0.5f), 0.f});
            tabs->addChild(item);
        }
        panel->addChild(tabs);
        s_tabMenu = tabs;

        auto content = CCLabelBMFont::create("", "chatFont.fnt");
        content->setAnchorPoint({0.f, 1.f});
        content->setAlignment(kCCTextAlignmentLeft);
        content->setScale(0.58f);
        content->setPosition({26.f, panelHeight - 112.f});
        panel->addChild(content);
        s_contentLabel = content;

        auto controls = CCMenu::create();
        controls->setPosition({panelWidth * 0.5f, 58.f});
        panel->addChild(controls);
        float actionGap = std::min(170.f, (panelWidth - 100.f) / 4.f);
        addButton(controls, "MODE", this, menu_selector(MacroPlayLayer::onFllMode), -1.5f * actionGap, 18.f, 92);
        addButton(controls, "STOP", this, menu_selector(MacroPlayLayer::onFllStop), -0.5f * actionGap, 18.f, 92);
        addButton(controls, "SAVE", this, menu_selector(MacroPlayLayer::onFllSave), 0.5f * actionGap, 18.f, 92);
        addButton(controls, "LOAD", this, menu_selector(MacroPlayLayer::onFllLoad), 1.5f * actionGap, 18.f, 92);
        addButton(controls, "FIX -", this, menu_selector(MacroPlayLayer::onFllFixMinus), -actionGap, -22.f, 82);
        addButton(controls, "FIX +", this, menu_selector(MacroPlayLayer::onFllFixPlus), 0.f, -22.f, 82);
        addButton(controls, "ANALYSE", this, menu_selector(MacroPlayLayer::onFllAnalyze), actionGap, -22.f, 112);
        addButton(controls, "AUTO FIX", this, menu_selector(MacroPlayLayer::onFllToggleRecovery), 0.f, -58.f, 104);

        auto status = CCLabelBMFont::create("Idle | Ready", "chatFont.fnt");
        status->setScale(0.48f);
        status->setPosition({panelWidth * 0.5f, 104.f});
        panel->addChild(status);

        s_fllPanel = panel;
        s_overlayMenu = controls;
        s_statusLabel = status;
        s_activeTab = 0;
        panel->setVisible(s_overlayVisible);
        refreshTab();
        refreshStatus();
        return true;
    }

    void update(float dt) {
        using namespace MacroRecorder;

        if (s_recoveryPending) {
            if (s_recoveryBase.empty()) {
                beginRecovery(this, false);
            } else {
                startNextRecoveryAttempt(this);
            }
            return;
        }
        PlayLayer::update(dt);
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        using namespace MacroRecorder;
        if (player == m_player1 || player == m_player2) {
            onPlayerDeath();
        }
        PlayLayer::destroyPlayer(player, object);
    }

    CheckpointObject* markCheckpoint() {
        auto* checkpoint = PlayLayer::markCheckpoint();
        using namespace MacroRecorder;

        // Snapshot only while recording in Practice Mode. Later checkpoints
        // replace this boundary, so a death rolls back to the newest one.
        if (s_mode == Mode::Record && m_isPracticeMode) {
            s_hasPracticeCheckpoint = true;
            s_checkpointEventCount = s_inputs.size();
            s_checkpointTick = s_currentTick;
            setStatus("Practice checkpoint saved (" +
                std::to_string(s_checkpointEventCount) + " events)");
        }
        return checkpoint;
    }

    void resetLevel() {
        using namespace MacroRecorder;

        bool rollbackPracticeRecording =
            s_mode == Mode::Record && m_isPracticeMode && s_hasPracticeCheckpoint;
        int resumeTick = s_checkpointTick;

        if (rollbackPracticeRecording) {
            if (s_inputs.size() > s_checkpointEventCount) {
                size_t removed = s_inputs.size() - s_checkpointEventCount;
                s_inputs.resize(s_checkpointEventCount);
                saveMacro();
                setStatus("Practice respawn: removed " + std::to_string(removed) +
                    " post-checkpoint actions (saved)");
            } else {
                setStatus("Practice respawn: recording restored to latest checkpoint");
            }
        }

        // Geometry Dash resets the level's simulation tick during respawn.
        // Preserve the recorder's checkpoint tick so new events continue on
        // the same macro timeline instead of starting again at tick zero.
        PlayLayer::resetLevel();
        if (rollbackPracticeRecording) {
            s_currentTick = resumeTick;
            s_playbackIndex = 0;
        } else {
            resetTickState();
            if (s_mode == Mode::Record && m_isPracticeMode) {
                s_hasPracticeCheckpoint = false;
                s_checkpointEventCount = 0;
                s_checkpointTick = 0;
            }
        }
    }

    void onQuit() {
        using namespace MacroRecorder;
        if (s_recoveryTesting || s_recoveryPending) cancelRecovery();
        if (s_playLayer == this) s_playLayer = nullptr;
        s_hasPracticeCheckpoint = false;
        s_checkpointEventCount = 0;
        s_checkpointTick = 0;
        s_overlayMenu = nullptr;
        s_statusLabel = nullptr;
        s_fllPanel = nullptr;
        s_contentLabel = nullptr;
        s_tabMenu = nullptr;
        PlayLayer::onQuit();
    }

    void onFllTab(CCObject* sender) {
        auto* item = static_cast<CCMenuItem*>(sender);
        if (!item) return;
        MacroRecorder::s_activeTab = item->getTag();
        MacroRecorder::refreshTab();
    }
    void onFllMode(CCObject*) { MacroRecorder::cycleMode(); MacroRecorder::refreshTab(); }
    void onFllStop(CCObject*) {
        if (MacroRecorder::s_mode == MacroRecorder::Mode::Record) {
            MacroRecorder::saveMacro();
        }
        MacroRecorder::s_mode = MacroRecorder::Mode::Idle;
        MacroRecorder::resetTickState();
        MacroRecorder::setStatus("Stopped");
        MacroRecorder::refreshTab();
    }
    void onFllSave(CCObject*) { MacroRecorder::saveMacro(); MacroRecorder::refreshTab(); }
    void onFllLoad(CCObject*) { MacroRecorder::loadMacro(); MacroRecorder::refreshTab(); }
    void onFllFixMinus(CCObject*) { MacroRecorder::applyManualFrameFix(-1); MacroRecorder::refreshTab(); }
    void onFllFixPlus(CCObject*) { MacroRecorder::applyManualFrameFix(1); MacroRecorder::refreshTab(); }
    void onFllAnalyze(CCObject*) { MacroRecorder::beginRecovery(this, true); MacroRecorder::s_activeTab = 2; MacroRecorder::refreshTab(); }
    void onFllToggleRecovery(CCObject*) {
        MacroRecorder::s_recoveryEnabled = !MacroRecorder::s_recoveryEnabled;
        MacroRecorder::setStatus(std::string("Automatic recovery ") +
            (MacroRecorder::s_recoveryEnabled ? "enabled" : "disabled"));
        MacroRecorder::refreshTab();
    }
    void onFllCancel(CCObject*) { MacroRecorder::cancelRecovery(); }
};

class $modify(MacroPauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();

        auto menu = CCMenu::create();
        menu->setPosition({0.f, 0.f});
        menu->setID("fll-macro-pause-toggle");

        auto logoPath = (Mod::get()->getResourcesDir() / "fll-logo.png").string();
        if (auto* logo = CCSprite::create(logoPath.c_str())) {
            auto item = CCMenuItemSpriteExtra::create(
                logo, this, menu_selector(MacroPauseLayer::onToggleFllUI)
            );
            item->setScale(0.095f);
            item->setPosition({
                this->getContentSize().width * 0.5f,
                this->getContentSize().height * 0.12f
            });
            menu->addChild(item);
        } else {
            MacroRecorder::addButton(
                menu, "FLL UI", this,
                menu_selector(MacroPauseLayer::onToggleFllUI),
                this->getContentSize().width * 0.5f,
                this->getContentSize().height * 0.12f,
                82
            );
        }
        this->addChild(menu, 1000);
    }

    void onToggleFllUI(CCObject*) {
        MacroRecorder::setOverlayVisible(!MacroRecorder::s_overlayVisible);
    }
};
