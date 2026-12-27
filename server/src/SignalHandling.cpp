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

#include "SignalHandling.h"
#include "Common.h"
#include <atomic>

static std::atomic<bool> gRequestedShutdown { false };
static std::atomic<bool> gFromSignal { false };
static std::atomic<bool> gShutdownDispatched { false };

#if defined(BEAMMP_LINUX) || defined(BEAMMP_APPLE)
#include <csignal>
#include <unistd.h>
static volatile sig_atomic_t gPendingShutdownSignals = 0;

static void UnixSignalHandler(int sig) {
    if (sig == SIGTERM || sig == SIGINT) {
        const sig_atomic_t count = gPendingShutdownSignals + 1;
        gPendingShutdownSignals = count;
        if (count >= 2) {
            _exit(1);
        }
    }
}
#endif // UNIX

#ifdef BEAMMP_WINDOWS
#include <windows.h>
static std::atomic<int> gWinCtrlSignals { 0 };
// return TRUE if handled, FALSE if not
BOOL WINAPI Win32CtrlC_Handler(DWORD CtrlType) {
    switch (CtrlType) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT: {
        const int count = gWinCtrlSignals.fetch_add(1, std::memory_order_acq_rel) + 1;
        gFromSignal.store(true, std::memory_order_release);
        RequestGracefulShutdown();
        if (count >= 2) {
            ExitProcess(1);
        }
        return TRUE;
    }
    }
    // we dont care for any others like CTRL_LOGOFF_EVENT and CTRL_SHUTDOWN_EVENT
    return FALSE;
}
#endif // WINDOWS

void RequestGracefulShutdown() {
    gRequestedShutdown.store(true, std::memory_order_release);
}

void SetupSignalHandlers() {
    // signal handlers for unix
#if defined(BEAMMP_LINUX) || defined(BEAMMP_APPLE)
    beammp_trace("registering handlers for signals");
    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGTERM, UnixSignalHandler);
#ifndef DEBUG
    std::signal(SIGINT, UnixSignalHandler);
#endif // DEBUG
#elif defined(BEAMMP_WINDOWS)
    beammp_trace("registering handlers for CTRL_*_EVENTs");
    SetConsoleCtrlHandler(Win32CtrlC_Handler, TRUE);
#endif
}

void ProcessPendingSignals() {
    bool fromSignal = gFromSignal.load(std::memory_order_acquire);
#if defined(BEAMMP_LINUX) || defined(BEAMMP_APPLE)
    if (gPendingShutdownSignals > 0) {
        fromSignal = true;
    }
#endif
    const bool shouldShutdown = fromSignal || gRequestedShutdown.load(std::memory_order_acquire);
    if (shouldShutdown && !gShutdownDispatched.exchange(true, std::memory_order_acq_rel)) {
        if (fromSignal) {
            beammp_info("gracefully shutting down via signal");
        }
        Application::GracefullyShutdown();
    }
}
