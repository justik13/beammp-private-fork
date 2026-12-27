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
// return TRUE if handled, FALSE if not
BOOL WINAPI Win32CtrlC_Handler(DWORD CtrlType) {
    switch (CtrlType) {
    case CTRL_C_EVENT:
        beammp_info("gracefully shutting down via CTRL+C");
        Application::GracefullyShutdown();
        return TRUE;
    case CTRL_BREAK_EVENT:
        beammp_info("gracefully shutting down via CTRL+BREAK");
        Application::GracefullyShutdown();
        return TRUE;
    case CTRL_CLOSE_EVENT:
        beammp_info("gracefully shutting down via close");
        Application::GracefullyShutdown();
        return TRUE;
    }
    // we dont care for any others like CTRL_LOGOFF_EVENT and CTRL_SHUTDOWN_EVENT
    return FALSE;
}
#endif // WINDOWS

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
#if defined(BEAMMP_LINUX) || defined(BEAMMP_APPLE)
    static sig_atomic_t sHandledCount = 0;
    const sig_atomic_t pending = gPendingShutdownSignals;
    if (pending > sHandledCount) {
        sHandledCount = pending;
        beammp_info("gracefully shutting down via signal");
        Application::GracefullyShutdown();
    }
#endif
}
