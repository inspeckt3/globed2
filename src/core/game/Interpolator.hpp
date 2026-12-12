#pragma once

#include <globed/core/data/PlayerState.hpp>
#include "SpeedTracker.hpp"
#include <deque>
#include <optional>

namespace globed {

class Interpolator {
public:
    Interpolator() = default;

    void addPlayer(int playerId);
    void removePlayer(int playerId);
    void resetPlayer(int playerId);
    bool hasPlayer(int playerId) const;
    void updatePlayer(const PlayerState& player, float curTimestamp);
    void updateNoop(int accountId, float curTimestamp);
    void tick(float dt, cocos2d::CCPoint cameraDelta, cocos2d::CCPoint cameraVector);

    PlayerState& getPlayerState(int playerId, PlayerStateFlags& outFlags);
    PlayerState& getNewerState(int playerId);
    const PlayerState* peekLatestState(int playerId) const {
        auto it = m_players.find(playerId);
        if (it == m_players.end() || it->second.frames.empty()) return nullptr;
        return &it->second.frames.back();
    }
    const PlayerState* peekInterpolatedState(int playerId) const {
        auto it = m_players.find(playerId);
        if (it == m_players.end()) return nullptr;
        return &it->second.interpolatedState;
    }
    // Private LAN experiment: move this spectator's read cursor forward once,
    // without rewriting packets, predicting physics, or resetting other players.
    bool rebaseSwitcherooSpectator(int playerId, const cocos2d::CCPoint& anchor) {
        if (m_platformer || m_realtime) return false;
        auto it = m_players.find(playerId);
        if (it == m_players.end()) return false;
        auto& s = it->second;
        if (s.frames.size() < 2) return false;
        for (size_t i = 0; i + 1 < s.frames.size(); ++i) {
            const auto& a = s.frames[i];
            const auto& b = s.frames[i + 1];
            if (!a.player1 || !b.player1 || a.player2 || b.player2 ||
                a.isDead || b.isDead || a.isPaused || b.isPaused ||
                a.deathCount != b.deathCount || a.deathCount != s.interpolatedState.deathCount) continue;
            const auto& p = *a.player1;
            const auto& q = *b.player1;
            if (p.iconType != PlayerIconType::Cube || q.iconType != PlayerIconType::Cube ||
                p.isUpsideDown != q.isUpsideDown || p.isMini != q.isMini) continue;
            if (!(a.timestamp > s.timeCounter && a.timestamp - s.timeCounter <= 0.15f &&
                  b.timestamp > a.timestamp && b.timestamp - a.timestamp <= 0.1f)) continue;
            if (!(p.position.x >= anchor.x && p.position.x <= anchor.x + 35.f &&
                  q.position.x > p.position.x && q.position.x <= anchor.x + 45.f &&
                  p.position.y >= anchor.y - 100.f && p.position.y <= anchor.y + 100.f &&
                  q.position.y >= anchor.y - 100.f && q.position.y <= anchor.y + 100.f)) continue;
            s.timeCounter = a.timestamp;
            s.lastDriftCorrection = a.timestamp;
            return true;
        }
        return false;
    }
    bool isPlayerStale(int playerId, float curTimestamp);

    // settings

    /// Enables low latency mode. This will slightly increase chance of players jittering / teleporting, especially on unstable or high-ping connections,
    /// but will decrease the time between a player moving and the move being rendered on your screen.
    void setLowLatencyMode(bool enable);

    /// Enables realtime mode. This is even stronger than the low latency mode, and will cause the interpolator to always use the latest available data.
    /// One frame of delay is still present for interpolation, so the movement will still be smooth in some capacity,
    /// but lost, delayed or misplaced packets will cause jitter.
    void setRealtimeMode(bool enable);

    /// Enables or disables camera corrections. When enabled, extra smoothing may be applied to players' movement using camera delta.
    /// This is useful to make players have no jitter on screen, but will interfere if camera movement isn't predictable, for example when spectating a player.
    void setCameraCorrections(bool enable);

    void setPlatformer(bool enable);

    void fullReset();

    struct LerpState {
        VectorSpeedTracker p1speedTracker;
        VectorSpeedTracker p2speedTracker;
        std::deque<PlayerState> frames;
        PlayerState interpolatedState{};
        size_t totalFrames = 0;
        std::optional<PlayerDeath> lastDeath;
        std::optional<SpiderTeleportData> lastSpiderTp1, lastSpiderTp2;
        uint8_t lastDeathCount = 0;
        float timeCounter = -100.0f;
        float lastDriftCorrection = -100.0f;
        float updatedAt = 0.0f;
        size_t hugeLagCounter = 0;

        std::optional<PlayerDeath> takeDeath();
        std::optional<SpiderTeleportData> takeSpiderTp(bool p1);
        bool takeJump(bool p1);
        PlayerState& oldestFrame();
        PlayerState& newestFrame();
    };

private:
    std::unordered_map<int, LerpState> m_players;
    size_t m_stationaryFrames = 0;
    bool m_realtime = false;
    bool m_lowLatency = false;
    bool m_platformer = false;
    bool m_cameraCorrections = true;

    bool isCameraStationary();
};

}