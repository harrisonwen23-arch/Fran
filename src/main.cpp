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
        auto menu = CCMenu::create();
        menu->setPosition({winSize.width - 150.f, winSize.height - 72.f});
        menu->setZOrder(1000);
        menu->setID("fll-macro-overlay");

        addButton(menu, "Mode", this, menu_selector(MacroPlayLayer::onFllMode), -100.f, 0.f);
        addButton(menu, "Save", this, menu_selector(MacroPlayLayer::onFllSave), -34.f, 0.f);
        addButton(menu, "Load", this, menu_selector(MacroPlayLayer::onFllLoad), 32.f, 0.f);
        addButton(menu, "Fix -", this, menu_selector(MacroPlayLayer::onFllFixMinus), -67.f, -38.f);
        addButton(menu, "Fix +", this, menu_selector(MacroPlayLayer::onFllFixPlus), 0.f, -38.f);
        addButton(menu, "Analyze", this, menu_selector(MacroPlayLayer::onFllAnalyze), 67.f, -38.f);
        addButton(menu, "Cancel", this, menu_selector(MacroPlayLayer::onFllCancel), 0.f, -76.f);

        auto label = CCLabelBMFont::create("Idle | Ready", "chatFont.fnt");
        label->setScale(0.38f);
        label->setPosition({0.f, -104.f});
        menu->addChild(label);

        this->addChild(menu);
        s_overlayMenu = menu;
        s_statusLabel = label;
        menu->setVisible(s_overlayVisible);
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
        PlayLayer::onQuit();
    }

    void onFllMode(CCObject*) { MacroRecorder::cycleMode(); }
    void onFllSave(CCObject*) { MacroRecorder::saveMacro(); }
    void onFllLoad(CCObject*) { MacroRecorder::loadMacro(); }
    void onFllFixMinus(CCObject*) { MacroRecorder::applyManualFrameFix(-1); }
    void onFllFixPlus(CCObject*) { MacroRecorder::applyManualFrameFix(1); }
    void onFllAnalyze(CCObject*) { MacroRecorder::beginRecovery(this, true); }
    void onFllCancel(CCObject*) { MacroRecorder::cancelRecovery(); }
};

class $modify(MacroPauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();

        auto menu = CCMenu::create();
        menu->setPosition({0.f, 0.f});
        menu->setID("fll-macro-pause-toggle");

        MacroRecorder::addButton(
            menu, "FLL UI", this,
            menu_selector(MacroPauseLayer::onToggleFllUI),
            this->getContentSize().width * 0.5f,
            this->getContentSize().height * 0.12f,
            82
        );
        this->addChild(menu, 1000);
    }

    void onToggleFllUI(CCObject*) {
        MacroRecorder::setOverlayVisible(!MacroRecorder::s_overlayVisible);
    }
};
