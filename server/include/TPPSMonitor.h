// BeamMP, the BeamNG.drive multiplayer mod.
// Copyright (C) 2024 BeamMP Ltd., BeamMP team and contributors.
//
// BeamMP Ltd. can be contacted by electronic mail via contact@beammp.com.
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU Affero General Public License as published
// by the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU Affero General Public License for more details.
//
// You should have received a copy of the GNU Affero General Public License
// along with this program.  If not, see <https://www.gnu.org/licenses/>.

#pragma once

#include "Common.h"
#include "TServer.h"
#include <atomic>
#include <optional>

class TNetwork;

class TPPSMonitor : public IThreaded {
public:
    explicit TPPSMonitor(TServer& Server);
    virtual ~TPPSMonitor() { }

    void operator()() override;

    void SetInternalPPS(int NewPPS) { mInternalPPS.store(NewPPS, std::memory_order_relaxed); }
    void IncrementInternalPPS() { mInternalPPS.fetch_add(1, std::memory_order_relaxed); }
    [[nodiscard]] int InternalPPS() const { return mInternalPPS.load(std::memory_order_relaxed); }
    void SetNetwork(TNetwork& Server) { mNetwork.store(&Server, std::memory_order_release); }

private:
    TNetwork* NetworkPtr() const { return mNetwork.load(std::memory_order_acquire); }

    TServer& mServer;
    std::atomic<TNetwork*> mNetwork { nullptr };
    std::atomic<int> mInternalPPS { 0 };
};
