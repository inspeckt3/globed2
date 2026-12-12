#include "Hooks.hpp"

#include "SettingsPopup.hpp"
#include <globed/core/RoomManager.hpp>
#include <globed/core/data/Event.hpp>
#include <globed/util/gd.hpp>
#include <globed/util/mh.hpp>
#include <Geode/utils/random.hpp>
#include <core/hooks/GJBaseGameLayer.hpp>
#include <core/net/NetworkManagerImpl.hpp>

#include <UIBuilder.hpp>
#include <asp/iter.hpp>
#include <cmath>

using namespace geode::prelude;

static bool g_ignoreNoclip = false;
static bool g_ignoreButtonBlock = true;
static bool g_p1Held = false;
static bool g_p2Held = false;

static bool g_realP1Held = false;
static bool g_realP2Held = false;

// when respawning player becomes visible again

namespace globed {

using SwitchType = APSSwitchEvent::SwitchType;

static void buttonPress(GlobedGJBGL* gjbgl, bool held, bool p2) {
    auto& b = p2 ? g_p2Held : g_p1Held;
    if (held == b) return;

    g_ignoreButtonBlock = true;
    gjbgl->handleButton(held, 1, !p2);
    g_ignoreButtonBlock = false;
}

// Game controller

// Limit direct state transfer to ordinary single-cube gameplay.
static bool lan5Cube(PlayerObject* p) {
    return p && !p->m_isDead && !p->m_isShip && !p->m_isBall &&
           !p->m_isBird && !p->m_isDart && !p->m_isRobot &&
           !p->m_isSpider && !p->m_isSwing && !p->m_isDashing &&
           !p->m_isGoingLeft;
}

static bool lan5Apply(PlayerObject* p, const PlayerObjectData& s) {
    if (!lan5Cube(p) || !s.extData || s.isUpsideDown != p->m_isUpsideDown ||
        s.isMini != (p->m_vehicleSize != 1.f)) return false;
    const float dx = s.position.x - p->m_position.x;
    if (!std::isfinite(dx) || !std::isfinite(s.position.y) ||
        dx < -8.f || dx > 65.f || std::abs(s.position.y - p->m_position.y) > 100.f)
        return false;
    const auto& e = *s.extData;
    p->setPosition(s.position);
    p->m_position = s.position;
    p->m_yVelocity = e.velocityY;
    p->m_platformerXVelocity = e.velocityX;
    p->m_isOnGround = s.isGrounded;
    p->m_isGoingLeft = s.isLookingLeft;
    p->m_isAccelerating = e.accelerating;
    p->m_accelerationOrSpeed = e.acceleration;
    p->m_fallStartY = e.fallStartY;
    p->m_gravity = e.gravity;
    p->m_gravityMod = e.gravityMod;
    p->m_isOnGround2 = e.isOnGround2;
    p->m_touchedPad = e.touchedPad;
    p->m_isUpsideDown = s.isUpsideDown;
    p->m_maybeIsFalling = e.maybeFalling;
    p->m_fallSpeed = e.fallSpeed;
    p->m_isOnGround4 = e.isOnGround4;
    return true;
}

void APSController::cancelHandoffHold() {
    if (m_handoffTarget && m_gjbgl) {
        m_gjbgl->m_fields->m_interpolator.cancelSwitcherooRebase(m_handoffTarget);
        if (auto rp = m_gjbgl->getPlayer(m_handoffTarget)) {
            setPlayerHidden(rp.get(), false);
        }
    }
    m_handoffHoldPos.reset();
    m_handoffTarget = 0;
    m_handoffRebased = false;
}

void APSController::restart() {
    this->cancelHandoffHold();
    m_pendingTarget = 0;
    m_activePlayer = m_pl->m_fields->m_myAccountId;
    m_meActive = true;
    m_gameActive = true;
    this->calculateNextSwitch();
}

void APSController::handleStateEvent(const APSFullStateEvent& event, int sender) {
    // is the settings popup currently open? if so, delay this till next frame to fix a nasty touch prio bug
    if (CCScene::get()->getChildByType<APSSettingsPopup>(0)) {
        FunctionQueue::get().queue([sr = WeakRef(m_pl), event, sender] {
            auto pl = sr.lock();
            if (!pl) return;
            pl->m_fields->m_controller.handleStateEvent(event, sender);
        });
        return;
    }

    log::debug(
        "(APS) State: game {}, player {}, indication {}, restarting {}",
        event.gameActive, event.activePlayer, event.playerIndication, event.restarting
    );

    this->cancelHandoffHold();
    m_pendingTarget = 0;
    m_settings.m_showNextPlayer = event.playerIndication;
    m_gameActive = event.gameActive;
    m_activePlayer = event.activePlayer;
    m_meActive = event.activePlayer == m_pl->m_fields->m_myAccountId;

    if (event.restarting) {
        m_gjbgl->causeLocalRespawn();
    }

    this->rehidePlayers();
}

void APSController::handleSwitchEvent(const APSSwitchEvent& event, int sender) {
    const int myId = m_pl->m_fields->m_myAccountId;
    const int owner = RoomManager::get().getRoomOwner();
    // Build 9: accept a genuine early state only from the current handoff target,
    // only on the outgoing controller, and only while its Build 8 bridge is open.
    if (event.type == event.Ready) {
        if (event.playerId != myId || !m_gameActive || m_meActive ||
            !m_handoffHoldPos || sender != m_handoffTarget || sender != m_activePlayer ||
            !event.readyState) return;
        const float elapsed = m_gjbgl->m_fields->m_timeCounter - m_handoffHoldStart;
        if (!(elapsed >= 0.f && elapsed < 0.15f) || m_gjbgl->isPaused() ||
            m_pl->m_level->isPlatformer() || m_gjbgl->m_gameState.m_isDualMode ||
            !lan5Cube(m_pl->m_player1)) return;
        auto& interp = m_gjbgl->m_fields->m_interpolator;
        const auto* latest = interp.peekLatestState(sender);
        const auto* rendered = interp.peekInterpolatedState(sender);
        auto s = *event.readyState;
        s.accountId = sender;
        if (!latest || !rendered || !latest->player1 || !rendered->player1 || !s.player1 ||
            latest->player2 || rendered->player2 || s.player2 || s.isDead || s.isPaused ||
            s.isInEditor || s.isEditorBuilding || latest->isDead || latest->isPaused ||
            rendered->isDead || rendered->isPaused || s.deathCount != latest->deathCount ||
            s.deathCount != rendered->deathCount || s.isPracticing != latest->isPracticing ||
            !(s.timestamp > latest->timestamp && s.timestamp - latest->timestamp <= 0.1f)) {
            log::info("[SWITCH-DIAG] B9 READY SKIPPED: stale or incompatible state");
            return;
        }
        const auto& p = *s.player1;
        const auto& q = *latest->player1;
        const auto& anchor = *m_handoffHoldPos;
        if (p.iconType != PlayerIconType::Cube || q.iconType != PlayerIconType::Cube ||
            !p.extData || p.isDashing || p.isLookingLeft ||
            p.isMini != q.isMini || p.isUpsideDown != q.isUpsideDown ||
            !(p.position.x >= anchor.x && p.position.x <= anchor.x + 4.f &&
              q.position.x >= anchor.x - 35.f && q.position.x <= p.position.x &&
              std::abs(p.position.y - anchor.y) <= 8.f &&
              std::abs(q.position.y - anchor.y) <= 100.f)) {
            log::info("[SWITCH-DIAG] B9 READY SKIPPED: position or mode mismatch");
            return;
        }
        // Use the ordinary receive path and its existing timestamp guards.
        // Never apply this packet to local physics or generate fake samples.
        interp.updatePlayer(s, m_gjbgl->m_fields->m_timeCounter);
        log::info("[SWITCH-DIAG] B9 READY ACCEPTED WaitMs: {}, X: {}, Time: {}",
                  elapsed * 1000.f, p.position.x, s.timestamp);
        return;
    }
    // The host requests a switch; only the current active player commits it.
    if (event.type == event.Switch) {
        if (sender != owner || event.playerId <= 0 || !m_gameActive) return;
        if (event.playerId == m_activePlayer) {
            m_pl->hideSwitchEffects();
            return;
        }
        if (!m_meActive || m_activePlayer != myId) return;
        APSSwitchEvent commit{event.playerId, event.Commit};
        auto s = m_gjbgl->getPlayerState();
        if (!s.isDead && !s.isPaused && !s.player2 && s.player1 &&
            s.player1->iconType == PlayerIconType::Cube && s.player1->extData &&
            lan5Cube(m_pl->m_player1) && !m_pl->m_level->isPlatformer() &&
            !m_gjbgl->m_gameState.m_isDualMode) {
            commit.snapshot = *s.player1;
        } else {
            log::info("[SWITCH-DIAG] SNAPSHOT SKIPPED Dead: {}, Paused: {}, Player2: {}, HasP1: {}, Cube: {}, Ext: {}, LocalCube: {}, Platformer: {}, Dual: {}",
                      s.isDead, s.isPaused, bool(s.player2), bool(s.player1),
                      s.player1 && s.player1->iconType == PlayerIconType::Cube,
                      s.player1 && bool(s.player1->extData), lan5Cube(m_pl->m_player1),
                      m_pl->m_level->isPlatformer(), m_gjbgl->m_gameState.m_isDualMode);
        }
        EventOptions opts{};
        opts.server = EventServer::Game;
        opts.reliable = true;
        opts.urgent = true;
        opts.sendBack = false;
        commit.send(opts);
        m_gjbgl->sendPlayerData(s);
        log::info("[SWITCH-DIAG] B10 COMMIT FLUSH Next: {}, Time: {}", event.playerId, s.timestamp);
        log::info("[SWITCH-DIAG] COMMIT SENT Next: {}, Snapshot: {}", event.playerId, bool(commit.snapshot));
        // Commit locally at the same state we transmitted; do not wait for an echo.
        this->handleSwitchEvent(commit, myId);
        return;
    }
    if (event.type == event.Commit || event.type == event.Fallback) {
        if (event.playerId <= 0 || !m_gameActive) return;
        if (event.type == event.Commit && sender != m_activePlayer) return;
        if (event.type == event.Fallback && sender != owner) return;
        if (event.playerId == m_pendingTarget) m_pendingTarget = 0;
        if (event.playerId == m_activePlayer) return;
    }

    if (event.type == event.Warning) {
        log::debug("(APS) Soon switching to {}", event.playerId);
        m_nextPlayer = event.playerId;

        // if showNextPlayer is enabled, only show the pre switch effect to the next player, to make it simpler
        // otherwise show to everyone and let them guess!
        bool meNext = m_nextPlayer == m_pl->m_fields->m_myAccountId;

        if (m_settings.m_showNextPlayer) {
            if (meNext) m_pl->showPreSwitchEffect();
            m_pl->showNextPlayerNotification(m_nextPlayer);
        } else {
            m_pl->showPreSwitchEffect();
        }

    } else if (event.type == event.Commit || event.type == event.Fallback) {
        log::debug("(APS) Now switching to {}!", event.playerId);
        this->cancelHandoffHold();
        auto* local = m_pl->m_player1;
        const bool wasActive = m_meActive;
        const bool nextActive = event.playerId == myId;
        bool applied = false;
        if (local) {
            log::info("[SWITCH-DIAG] PRE Active: {}, Next: {}, X: {}, Y: {}, LevelTime: {}, Clock: {}",
                      wasActive, nextActive, local->m_position.x, local->m_position.y,
                      m_gjbgl->m_gameState.m_levelTime, m_gjbgl->m_fields->m_timeCounter);
            if (!wasActive) {
                auto& interp = m_gjbgl->m_fields->m_interpolator;
                auto latest = interp.peekLatestState(m_activePlayer);
                auto rendered = interp.peekInterpolatedState(m_activePlayer);
                if (latest && latest->player1 && rendered && rendered->player1) {
                    const auto& a = rendered->player1->position;
                    const auto& b = latest->player1->position;
                    log::info("[SWITCH-DIAG] REMOTE RenderedX: {}, RenderedY: {}, LatestX: {}, LatestY: {}, DeltaX: {}",
                              a.x, a.y, b.x, b.y, b.x - a.x);
                    log::info("[SWITCH-DIAG] BUFFER LatestTime: {}, InterpolatedTime: {}, DelayMs: {}",
                              latest->timestamp, rendered->timestamp,
                              (latest->timestamp - rendered->timestamp) * 1000.f);
                }
            }
            if (event.snapshot && nextActive && !wasActive &&
                !m_pl->m_level->isPlatformer() && !m_gjbgl->m_gameState.m_isDualMode &&
                !m_gjbgl->isPaused()) {
                const float oldX = local->m_position.x;
                applied = lan5Apply(local, *event.snapshot);
                log::info("[SWITCH-DIAG] AUTHORITATIVE Applied: {}, SentX: {}, DeltaX: {}",
                          applied, event.snapshot->position.x, local->m_position.x - oldX);
            }
            if (wasActive && !nextActive && event.snapshot) {
                m_handoffTarget = event.playerId;
                m_handoffHoldPos = event.snapshot->position;
                m_handoffHoldStart = m_gjbgl->m_fields->m_timeCounter;
                m_gjbgl->m_fields->m_interpolator.queueSwitcherooRebase(m_handoffTarget, *m_handoffHoldPos);
                log::info("[SWITCH-DIAG] BRIDGE START X: {}", m_handoffHoldPos->x);
            }
        }
        if (event.type == event.Fallback)
            log::warn("[SWITCH-DIAG] FALLBACK: no authoritative commit in time");

        m_activePlayer = event.playerId;
        m_meActive = m_activePlayer == m_pl->m_fields->m_myAccountId;
        m_pl->hideSwitchEffects();

        if (m_meActive) {
            m_pl->showSwitchEffect();

            // did it switch to us while dead? if so, respawn because otherwise we'll be dead forever
            if (m_pl->m_player1->m_isDead) {
                log::debug("(APS) Switched to us while dead, respawning...");
                m_gjbgl->causeLocalRespawn();
            }
        }

        this->rehidePlayers();
        this->repushButtons();
        if (m_handoffHoldPos) {
            // Do not let the stale remote icon or camera take over yet.
            m_gjbgl->setCameraFollowPlayer(nullptr);
            if (auto rp = m_gjbgl->getPlayer(m_handoffTarget)) {
                setPlayerHidden(rp.get(), true);
            }
        }
        if (m_meActive) {
            m_gjbgl->setCameraFollowPlayer(nullptr);
            setPlayerHidden(m_pl->m_player1, false);
            if (applied) {
                // Capture once, then send the same real state over the urgent
                // handoff path and the original normal player-data path.
                auto s = m_gjbgl->getPlayerState();
                if (event.type == event.Commit && !s.isDead && !s.isPaused &&
                    !s.isInEditor && !s.isEditorBuilding && !s.player2 && s.player1 &&
                    s.player1->iconType == PlayerIconType::Cube && s.player1->extData &&
                    !s.player1->isDashing && !s.player1->isLookingLeft) {
                    APSSwitchEvent ready{sender, event.Ready};
                    ready.snapshot = *s.player1;
                    ready.readyState = s;
                    EventOptions opts{};
                    opts.server = EventServer::Game;
                    opts.reliable = true;
                    opts.urgent = true;
                    opts.sendBack = false;
                    ready.send(opts);
                    log::info("[SWITCH-DIAG] B9 READY SENT To: {}, X: {}, Time: {}",
                              sender, s.player1->position.x, s.timestamp);
                }
                m_gjbgl->sendPlayerData(s);
            }
        }
        if (local) {
            log::info("[SWITCH-DIAG] POST Active: {}, X: {}, Y: {}, LevelTime: {}, Clock: {}",
                      m_meActive, local->m_position.x, local->m_position.y,
                      m_gjbgl->m_gameState.m_levelTime, m_gjbgl->m_fields->m_timeCounter);
        }
    }
}

void APSController::rehidePlayers() {
    for (auto& [id, player] : m_gjbgl->m_fields->m_players) {
        player->setForceHide(id != m_activePlayer);
    }
    m_gjbgl->setSpectating(!m_meActive);
}

void APSController::repushButtons() {
    buttonPress(m_gjbgl, g_realP1Held, false);
    buttonPress(m_gjbgl, g_realP2Held, true);
}

void APSController::rescheduleNextSwitch(float delayS) {
    m_nextSwitch = asp::Instant::now() + asp::Duration::fromSecs(delayS);
}

std::optional<APSSwitchEvent> APSController::poll() {
    if (!m_gameActive) return std::nullopt;

    auto untilSwitch = m_nextSwitch.until();

    if (untilSwitch.isZero()) {
        // switch now
        this->calculateNextSwitch();
        int player = m_detNext ? m_detNext : this->pickNextPlayer();
        m_detNext = 0;

        return APSSwitchEvent {
            player, SwitchType::Switch,
        };
    } else if (!m_warned && untilSwitch < asp::Duration::fromSecs(m_settings.m_warningDelay)) {
        // calculate player and show warning
        m_detNext = this->pickNextPlayer();
        m_warned = true;

        return APSSwitchEvent {
            m_detNext, SwitchType::Warning,
        };
    }

    return std::nullopt;
}

void APSController::calculateNextSwitch() {
    m_warned = false;

    float var = std::abs(m_settings.m_intervalVar);
    float base = std::abs(m_settings.m_interval);
    float untilNext = utils::random::generate<float>(base - var, base + var);
    m_nextSwitch = asp::Instant::now() + asp::Duration::fromSecs(untilNext);
}

int APSController::pickNextPlayer() {
    switch (m_settings.m_cycleAlgo) {
        case APSSelectionAlgorithm::FairRandom: {
            if (m_pqueue.empty()) {
                this->getAllPlayers();
                utils::random::shuffle(m_pqueue);

                // ensure that the same person can't play twice in a row!
                if (m_pqueue.back() == m_activePlayer) {
                    std::swap(m_pqueue.front(), m_pqueue.back());
                }
            }

            int ret = m_pqueue.back();
            m_pqueue.pop_back();
            return ret;
        } break;

        case APSSelectionAlgorithm::Sequential: {
            if (m_pqueue.empty()) {
                this->getAllPlayers();
                std::ranges::sort(m_pqueue);
            }

            int ret = m_pqueue.back();
            m_pqueue.pop_back();
            return ret;
        } break;

        case APSSelectionAlgorithm::Random: {
            // yes it's not efficient but we recollect all players into the vector every time,
            // so that we dont miss people that newly joined
            this->getAllPlayers();

            while (true) {
                int next = m_pqueue[utils::random::generate(0, m_pqueue.size())];
                if (next != m_activePlayer || m_pqueue.size() == 1) return next;
            }
        } break;
    }

    return 0;
}

void APSController::getAllPlayers() {
    m_pqueue = asp::iter::keys(m_gjbgl->m_fields->m_players).collect();
    m_pqueue.push_back(m_pl->m_fields->m_myAccountId);
}

// PlayLayer

bool APSPlayLayer::init(GJGameLevel* level, bool a) {
    if (!PlayLayer::init(level, a)) return false;

    auto& fields = *m_fields.self();
    fields.m_myAccountId = GJAccountManager::get()->m_accountID;
    fields.m_controller.m_pl = this;
    fields.m_controller.m_gjbgl = GlobedGJBGL::get(this);
    fields.m_controlling = RoomManager::get().isOwner();

    fields.m_fullStateListener = APSFullStateEvent::listen([this](const auto& ev, const auto& opts) {
        m_fields->m_controller.handleStateEvent(ev, opts.sender);
    });

    fields.m_switchListener = APSSwitchEvent::listen([this](const auto& ev, const auto& opts) {
        m_fields->m_controller.handleSwitchEvent(ev, opts.sender);
    });

    this->addEventListener(
        KeybindSettingPressedEventV3(Mod::get(), "keybind-force-switch"),
        [this](Keybind const& keybind, bool down, bool repeat, double time) {
            if (repeat || !down) return;
            m_fields->m_controller.rescheduleNextSwitch(0.f);
        }
    );

    float glowScale = 1.5f;

    fields.m_switchGlow = Build(NineSlice::create("switch-screen-glow.png"_spr))
        .scale(glowScale)
        .zOrder(11)
        .contentSize(CCDirector::get()->getWinSize() / glowScale)
        .visible(false)
        .id("switch-glow"_spr)
        .parent(m_uiLayer)
        .anchorPoint(0.f, 0.f);

    fields.m_switchPreglow = Build(NineSlice::create("switch-screen-preglow.png"_spr))
        .scale(glowScale)
        .zOrder(10)
        .contentSize(CCDirector::get()->getWinSize() / glowScale)
        .visible(false)
        .id("switch-preglow"_spr)
        .parent(m_uiLayer)
        .anchorPoint(0.f, 0.f);

    if (mh::isHackEnabled(mh::MH_FRAME_EXTRAPOLATION)) {
        mh::setHackEnabled(mh::MH_FRAME_EXTRAPOLATION, false);
        PopupManager::get().alert(
            "Globed Warning",
            "<cy>Frame Extrapolation</c> in <cy>Mega Hack</c> is not compatible with this mode, so it has been disabled."
        ).showQueue();
    }

    return true;
}

void APSPlayLayer::destroyPlayer(PlayerObject* player, GameObject* obj) {
    auto& mod = APSModule::get();
    auto& fields = *m_fields.self();
    auto& controller = fields.m_controller;
    auto gameLayer = GlobedGJBGL::get();

    if (!gameLayer || controller.m_meActive || controller.m_activePlayer == 0) {
        PlayLayer::destroyPlayer(player, obj);
        return;
    }

    // noclip if spectating another player
    if (obj != m_anticheatSpike && !g_ignoreNoclip && (player == gameLayer->m_player1 || player == gameLayer->m_player2)) {
        // log::debug("(APS) Noclipping death");
        return;
    }

    PlayLayer::destroyPlayer(player, obj);
}

void APSPlayLayer::showSwitchEffect() {
    this->showEffect(false);
}

void APSPlayLayer::showPreSwitchEffect() {
    this->showEffect(true);
}

void APSPlayLayer::showNextPlayerNotification(int id) {
    auto gjbgl = GlobedGJBGL::get(this);
    cue::Icons icons;
    std::string username;

    auto player = gjbgl->getPlayer(id);
    if (player) {
        auto& ddata = player->displayData();
        icons = convertPlayerIcons(ddata.icons);
        username = ddata.username;
    } else if (id == m_fields->m_myAccountId) {
        icons = getPlayerIcons();
        username = "you";
    } else {
        return;
    }

    auto icon = LazyPlayerIcon::create(icons);

    Notification::create(fmt::format("Switching to {} soon!", username), icon, 0.5f)->show();
}

void APSPlayLayer::showEffect(bool presw) {
    auto& fields = *m_fields.self();
    auto node = presw ? fields.m_switchPreglow : fields.m_switchGlow;

    this->hideSwitchEffects();

    node->setOpacity(0);
    node->runAction(
        CCSequence::create(
            CCShow::create(),
            CCFadeIn::create(presw ? 0.01f : 0.f),
            CCDelayTime::create(presw ? 99999.f : 0.4f),
            CCFadeOut::create(0.1f),
            CCHide::create(),
            nullptr
        )
    );
}

void APSPlayLayer::hideSwitchEffects() {
    auto& fields = *m_fields.self();
    fields.m_switchPreglow->setVisible(false);
    fields.m_switchPreglow->stopAllActions();
    fields.m_switchGlow->setVisible(false);
    fields.m_switchGlow->stopAllActions();

}

void APSPlayLayer::handlePlayerDeath(const PlayerDeath& death, RemotePlayer* player) {
    if (player->id() == m_fields->m_controller.m_activePlayer) {
        log::info("Handling death from {}", player->displayData().username);
        g_ignoreNoclip = true;
        GlobedGJBGL::get(this)->killLocalPlayer();
        g_ignoreNoclip = false;
    }
}

bool APSPlayLayer::shouldBlockInput() {
    auto& controller = m_fields->m_controller;
    return !controller.m_meActive && controller.m_activePlayer != 0;
}

void APSPlayLayer::restartSwitchCycle() {
    auto& fields = *m_fields.self();

    // start the game and send full state
    fields.m_controller.restart();
    this->sendFullState(true);
}

void APSPlayLayer::sendFullState(bool restarting) {
    auto& fields = *m_fields.self();

    // collect the game state and send to all users
    APSFullStateEvent ev{
        fields.m_controller.m_activePlayer,
        fields.m_controller.m_gameActive,
        fields.m_controller.m_settings.m_showNextPlayer,
        restarting
    };

    EventOptions opts{};
    opts.server = EventServer::Game;
    opts.sendBack = true;
    ev.send(opts);
}

void APSPlayLayer::updateSettings(const APSSettings& settings) {
    auto& set = m_fields->m_controller.m_settings;
    set = settings;

    // validate settings

    // interval must be at least 1 second
    set.m_interval = std::max(set.m_interval, 1.f);

    // variance cannot be higher than the base interval
    set.m_intervalVar = std::min(set.m_intervalVar, set.m_interval - 1.f);

    // warning delay cannot be higher than the base interval
    set.m_warningDelay = std::min(set.m_warningDelay, set.m_interval - 1.f);
}

void APSPlayLayer::handleUpdate(float dt) {
    auto& fields = *m_fields.self();
    auto& controller = fields.m_controller;
    auto self = GlobedGJBGL::get(this);

    if (fields.m_controlling) {
        const float clock = self->m_fields->m_timeCounter;
        if (controller.m_pendingTarget && clock >= controller.m_pendingUntil) {
            int target = controller.m_pendingTarget;
            controller.m_pendingTarget = 0;
            if (target != controller.m_activePlayer) {
                APSSwitchEvent fallback{target, SwitchType::Fallback};
                EventOptions opts{};
                opts.server = EventServer::Game;
                opts.urgent = true;
                opts.reliable = true;
                opts.sendBack = true;
                fallback.send(opts);
            }
        }
        auto ev = controller.poll();
        if (ev) {
            EventOptions opts{};
            opts.server = EventServer::Game;
            opts.sendBack = true;
            const bool switching = ev->type == SwitchType::Switch && ev->playerId != controller.m_activePlayer;
            if (switching) {
                controller.m_pendingTarget = ev->playerId;
                controller.m_pendingUntil = clock + 0.35f;
                opts.urgent = true;
                opts.reliable = true;
            }
            const bool localOwnerSwitch = switching && ev->playerId > 0 &&
                controller.m_gameActive && controller.m_meActive &&
                controller.m_activePlayer == fields.m_myAccountId &&
                RoomManager::get().isOwner() && !self->isPaused();
            if (localOwnerSwitch) {
                log::info("[SWITCH-DIAG] B10 LOCAL REQUEST Next: {}", ev->playerId);
                controller.handleSwitchEvent(*ev, fields.m_myAccountId);
            } else {
                ev->send(opts);
                if (switching && !self->isPaused()) {
                    auto state = self->getPlayerState();
                    self->sendPlayerData(state);
                    log::info("[SWITCH-DIAG] B10 REQUEST FLUSH Next: {}, Time: {}", ev->playerId, state.timestamp);
                }
            }
        }
    }

    // Bridge only the outgoing player's spectator transition. Never reset the
    // interpolation clock repeatedly. Prefer a brief hold over a backward snap.
    if (controller.m_handoffHoldPos) {
        const auto anchor = *controller.m_handoffHoldPos;
        const float elapsed = self->m_fields->m_timeCounter - controller.m_handoffHoldStart;
        auto rp = self->getPlayer(controller.m_handoffTarget);
        bool valid = !controller.m_meActive && controller.m_activePlayer == controller.m_handoffTarget &&
                     lan5Cube(m_player1) && !self->m_gameState.m_isDualMode &&
                     !self->isPaused() && rp && rp->player1() && !rp->player1()->m_isDead;
        float remoteX = valid ? rp->player1()->getLastPosition().x : anchor.x;
        bool caught = valid && remoteX >= anchor.x;
        // The normal interpolation pass now handles the one-time rebase.
        if (valid && !caught && elapsed >= 0.f && elapsed < 0.15f) {
            m_player1->setPosition(anchor);
            m_player1->m_position = anchor;
            self->setCameraFollowPlayer(nullptr);
            setPlayerHidden(m_player1, false);
            setPlayerHidden(m_player2, true);
            setPlayerHidden(self->m_fields->m_ghost.get(), true);
            setPlayerHidden(rp.get(), true);
            buttonPress(self, false, false);
            return;
        }
        log::info("[SWITCH-DIAG] BRIDGE END Caught: {}, Valid: {}, WaitMs: {}, DeltaX: {}",
                  caught, valid, elapsed * 1000.f, remoteX - anchor.x);
        controller.cancelHandoffHold();
    }
    bool takeOverCamera = false;
    if (!controller.m_meActive && controller.m_activePlayer != 0) {
        auto rp = self->getPlayer(controller.m_activePlayer);
        if (rp) {
            this->handleUpdateFromRp(m_player1, rp.get(), false);
            this->handleUpdateFromRp(m_player2, rp.get(), true);
            self->setCameraFollowPlayer(rp->player1());
            takeOverCamera = true;

            buttonPress(self, rp->player1()->isHolding(), false);
            buttonPress(self, rp->player2()->isHolding(), true);
        } else {
            log::warn("active player {} not found!", controller.m_activePlayer);
            controller.m_activePlayer = 0;
        }
    }

    if (!takeOverCamera) {
        self->setCameraFollowPlayer(nullptr);
    }

    // takeOverCamera = false;
    setPlayerHidden(m_player1, takeOverCamera);
    setPlayerHidden(m_player2, takeOverCamera);
    setPlayerHidden(self->m_fields->m_ghost.get(), takeOverCamera);
}

void APSPlayLayer::handleUpdateFromRp(PlayerObject* local, RemotePlayer* rp, bool isPlayer2) {
    auto p1 = isPlayer2 ? rp->player2() : rp->player1();
    if (p1->m_isDead) return;

    auto pos = p1->getLastPosition();

    local->setPosition(pos);
    local->m_position = pos;
    local->m_yVelocity = p1->m_yVelocity;
    local->m_platformerXVelocity = p1->m_platformerXVelocity;
    local->m_isOnGround = p1->m_isOnGround;
    local->m_isGoingLeft = p1->m_isGoingLeft;
    local->m_isAccelerating = p1->m_isAccelerating;
    local->m_accelerationOrSpeed = p1->m_accelerationOrSpeed;
    local->m_fallStartY = p1->m_fallStartY;
    local->m_gravity = p1->m_gravity;
    local->m_gravityMod = p1->m_gravityMod;
    local->m_isOnGround2 = p1->m_isOnGround2;
    local->m_touchedPad = p1->m_touchedPad;
    local->m_isUpsideDown = p1->m_isUpsideDown;
    local->m_maybeIsFalling = p1->m_maybeIsFalling;
    local->m_fallSpeed = p1->m_fallSpeed;
    local->m_isOnGround4 = p1->m_isOnGround4;

    // m_player1->m_isRotating = p1->m_isRotating;
    // m_player1->m_isSideways = p1->m_isSideways;
    // m_player1->m_isDashing = p1->m_isDashing;
}

APSPlayLayer* APSPlayLayer::get(GJBaseGameLayer* gjbgl) {
    if (!gjbgl || gjbgl->m_isEditor) {
        gjbgl = globed::get<GameManager>()->m_playLayer;
    }

    return static_cast<APSPlayLayer*>(gjbgl);
}

// GJBGL

void APSGJBGL::handleButton(bool a, int b, bool p1) {
    auto pl = APSPlayLayer::get(this);
    if (!pl || !pl->shouldBlockInput() || g_ignoreButtonBlock) {
        GJBaseGameLayer::handleButton(a, b, p1);

        // log::debug("(APS) Button {} {} {}", a, b, p1);
        auto& b = p1 ? g_p1Held : g_p2Held;
        b = a;
    }
}

// TODO: also fyi player2 field is not flipped
// if like flip 2p controls is enabled
void APSGJBGL::processQueuedButtons(float dt, bool clearInputQueue) {
    for (auto& btn : m_queuedButtons) {
        if (btn.m_isPlayer2) {
            auto& v = m_gameState.m_isDualMode ? g_realP2Held : g_realP1Held;
            v = btn.m_isPush;
        } else {
            g_realP1Held = btn.m_isPush;
        }
    }
    GJBaseGameLayer::processQueuedButtons(dt, clearInputQueue);
}

// PauseLayer

void APSPauseLayer::customSetup() {
    PauseLayer::customSetup();

    if (!NetworkManagerImpl::get().isConnected()) {
        return;
    }

    auto& rm = RoomManager::get();
    if (!rm.isOwner()) {
        return;
    }

    auto pl = APSPlayLayer::get();
    if (!pl || !pl->m_fields->m_controller.m_pl) {
        log::warn("pl = {}, controller = {}", pl, pl ? (void*)pl->m_fields->m_controller.m_pl : nullptr);
        globed::toastError("[Globed] APSPlayLayer not properly initialized");
        return;
    }

    auto winSize = globed::get<CCDirector>()->getWinSize();

    auto menu = this->getChildByID("playerlist-menu"_spr);
    if (!menu) {
        log::error("playerlist-menu not found, cannot add aps button!");
        return;
    }

    Build<CCSprite>::create("icon-switcheroo.png"_spr)
        .scale(0.9f)
        .intoMenuItem(+[] {
            if (APSPlayLayer::get()) APSSettingsPopup::create()->show();
        })
        .scaleMult(1.2f)
        .id("btn-switcheroo"_spr)
        .parent(menu);

    menu->updateLayout();
}

void APSPlayerObject::update(float dt) {
    PlayerObject::update(dt);
}

}
