// BeamMP, the BeamNG.drive multiplayer mod.
// Copyright (C) 2024 BeamMP Ltd., BeamMP team and contributors.
// Licensed under AGPL-3.0 (or later), see <https://www.gnu.org/licenses/>.

#pragma once

#include <cstdint>

#pragma pack(push, 1)
struct BinaryPosPacket {
    char code[2];         // 0..1:  'Z', 'b'
    uint16_t pid;         // 2..3:  player ID
    uint16_t vid;         // 4..5:  vehicle ID
    uint16_t ownerId;     // 6..7:  logical owner ID (0xFFFF = same as pid)
    double sendMs;        // 8..15: sender server-synced time (ms) or local time (ms)
    uint32_t seq;         // 16..19: monotonic sequence per vehicle
    uint8_t kind;         // 20:    0=player, 1=traffic, 2=prop
    uint8_t generation;   // 21:    ownership/spawn generation
    uint8_t flags;        // 22:    bit0=teleport, bit1=clockSynced, bit2=brakeLight, bit3=sigL, bit4=sigR, bit5=lowbeam, bit6=highbeam, bit7=handbrake
    uint8_t simSpeedQ;    // 23:    simSpeed * 100 (100 = 1.0)
    float pos[3];         // 24..35
    float vel[3];         // 36..47
    float rot[4];         // 48..63
    float rvel[3];        // 64..75
    int16_t steerQ;       // 76..77: [-1..1] * 32767
    uint8_t throttleQ;    // 78:    [0..1] * 255
    uint8_t brakeQ;       // 79:    [0..1] * 255
    uint8_t clutchQ;      // 80:    [0..1] * 255
    uint8_t reserved;     // 81
    uint16_t senderRttMs; // 82..83
};
#pragma pack(pop)

static_assert(sizeof(BinaryPosPacket) == 84, "BinaryPosPacket must be 84 bytes");
