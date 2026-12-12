#include "Events.hpp"
#include <dbuf/ByteWriter.hpp>
#include <dbuf/ByteReader.hpp>
#include <bit>
#include <cmath>

using namespace geode::prelude;

namespace globed {

std::vector<uint8_t> APSFullStateEvent::encode() const {
    dbuf::ByteWriter<> writer;

    writer.writeI32(activePlayer);

    uint8_t flags = 0;
    if (this->gameActive) flags |= 0b00000001;
    if (this->playerIndication) flags |= 0b00000010;
    if (this->restarting) flags |= 0b00000100;

    writer.writeU8(flags);

    return std::move(writer).intoInner();
}

Result<APSFullStateEvent> APSFullStateEvent::decode(std::span<const uint8_t> data) {
    dbuf::ByteReader reader(data);
    int activePlayer = GEODE_UNWRAP(reader.readI32());
    uint8_t flags = GEODE_UNWRAP(reader.readU8());

    bool active = (flags & 0b00000001) != 0;
    bool indication = (flags & 0b00000010) != 0;
    bool restart = (flags & 0b00000100) != 0;

    return Ok(APSFullStateEvent {
        activePlayer, active, indication, restart
    });
}

std::vector<uint8_t> APSSwitchEvent::encode() const {
    dbuf::ByteWriter<> writer;
    writer.writeI32(playerId);
    writer.writeU8(type);
    if (type == Commit || type == Ready) {
        const bool hasSnapshot = snapshot && snapshot->extData && (type != Ready || readyState.has_value());
        writer.writeU8(hasSnapshot ? 1 : 0);
        if (hasSnapshot) {
            const auto& p = *snapshot;
            const auto& e = *p.extData;
            for (float v : {p.position.x, p.position.y, e.velocityX, e.velocityY,
                            e.acceleration, e.fallStartY, e.gravityMod, e.gravity,
                            e.fallSpeed}) {
                writer.writeI32(std::bit_cast<int32_t>(v));
            }
            uint8_t flags = 0;
            if (p.isGrounded) flags |= 1;
            if (p.isUpsideDown) flags |= 2;
            if (p.isMini) flags |= 4;
            if (e.accelerating) flags |= 8;
            if (e.isOnGround2) flags |= 16;
            if (e.touchedPad) flags |= 32;
            if (e.maybeFalling) flags |= 64;
            if (e.isOnGround4) flags |= 128;
            writer.writeU8(flags);
            if (type == Ready) {
                const auto& s = *readyState;
                writer.writeI32(std::bit_cast<int32_t>(s.timestamp));
                writer.writeI32(std::bit_cast<int32_t>(p.rotation));
                writer.writeI32(static_cast<int32_t>(s.percentage));
                writer.writeU8(s.frameNumber);
                writer.writeU8(s.deathCount);
                uint8_t sf = 0;
                if (s.isDead) sf |= 1;
                if (s.isPaused) sf |= 2;
                if (s.isPracticing) sf |= 4;
                if (s.isInEditor) sf |= 8;
                if (s.isEditorBuilding) sf |= 16;
                if (s.isLastDeathReal) sf |= 32;
                writer.writeU8(sf);
                int32_t pf = 0;
                if (p.isVisible) pf |= 1;
                if (p.isLookingLeft) pf |= 2;
                if (p.isDashing) pf |= 4;
                if (p.isStationary) pf |= 8;
                if (p.isFalling) pf |= 16;
                if (p.isRotating) pf |= 32;
                if (p.isSideways) pf |= 64;
                if (p.didJustJump) pf |= 128;
                if (p.isFlipped) pf |= 256;
                if (p.isHolding) pf |= 512;
                writer.writeI32(pf);
            }
        }
    }
    return std::move(writer).intoInner();
}

Result<APSSwitchEvent> APSSwitchEvent::decode(std::span<const uint8_t> data) {
    dbuf::ByteReader reader(data);
    auto playerId = GEODE_UNWRAP(reader.readI32());
    auto type = GEODE_UNWRAP(reader.readU8());

    APSSwitchEvent out{playerId, SwitchType{type}};
    if (out.type == Commit || out.type == Ready) {
        auto hasSnapshot = GEODE_UNWRAP(reader.readU8());
        if (hasSnapshot) {
            PlayerObjectData p{};
            p.iconType = PlayerIconType::Cube;
            ExtendedPlayerData e{};
            float* values[] = {&p.position.x, &p.position.y, &e.velocityX,
                               &e.velocityY, &e.acceleration, &e.fallStartY,
                               &e.gravityMod, &e.gravity, &e.fallSpeed};
            bool valid = true;
            for (auto* v : values) {
                auto bits = GEODE_UNWRAP(reader.readI32());
                *v = std::bit_cast<float>(static_cast<int32_t>(bits));
                valid = valid && std::isfinite(*v);
            }
            auto flags = GEODE_UNWRAP(reader.readU8());
            p.isGrounded = (flags & 1) != 0;
            p.isUpsideDown = (flags & 2) != 0;
            p.isMini = (flags & 4) != 0;
            e.accelerating = (flags & 8) != 0;
            e.isOnGround2 = (flags & 16) != 0;
            e.touchedPad = (flags & 32) != 0;
            e.maybeFalling = (flags & 64) != 0;
            e.isOnGround4 = (flags & 128) != 0;
            p.extData = e;
            if (out.type == Ready) {
                PlayerState s{};
                auto ts = GEODE_UNWRAP(reader.readI32());
                auto rot = GEODE_UNWRAP(reader.readI32());
                auto percent = GEODE_UNWRAP(reader.readI32());
                s.timestamp = std::bit_cast<float>(static_cast<int32_t>(ts));
                p.rotation = std::bit_cast<float>(static_cast<int32_t>(rot));
                valid = valid && std::isfinite(s.timestamp) && std::isfinite(p.rotation) &&
                        percent >= 0 && percent <= 65535;
                s.percentage = static_cast<uint16_t>(percent);
                s.frameNumber = GEODE_UNWRAP(reader.readU8());
                s.deathCount = GEODE_UNWRAP(reader.readU8());
                auto sf = GEODE_UNWRAP(reader.readU8());
                s.isDead = (sf & 1) != 0;
                s.isPaused = (sf & 2) != 0;
                s.isPracticing = (sf & 4) != 0;
                s.isInEditor = (sf & 8) != 0;
                s.isEditorBuilding = (sf & 16) != 0;
                s.isLastDeathReal = (sf & 32) != 0;
                auto pf = GEODE_UNWRAP(reader.readI32());
                p.isVisible = (pf & 1) != 0;
                p.isLookingLeft = (pf & 2) != 0;
                p.isDashing = (pf & 4) != 0;
                p.isStationary = (pf & 8) != 0;
                p.isFalling = (pf & 16) != 0;
                p.isRotating = (pf & 32) != 0;
                p.isSideways = (pf & 64) != 0;
                p.didJustJump = (pf & 128) != 0;
                p.isFlipped = (pf & 256) != 0;
                p.isHolding = (pf & 512) != 0;
                s.player1 = p;
                if (valid) out.readyState = s;
            }
            if (valid) out.snapshot = p;
        }
    }
    return Ok(std::move(out));
}

}
