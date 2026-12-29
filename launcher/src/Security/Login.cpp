/*
 Copyright (C) 2024 BeamMP Ltd., BeamMP team and contributors.
 Licensed under AGPL-3.0 (or later), see <https://www.gnu.org/licenses/>.
 SPDX-License-Identifier: AGPL-3.0-or-later
*/


#include "Http.h"
#include "Logger.h"
#include "Network/network.hpp"
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>

namespace fs = std::filesystem;
std::string PublicKey;
std::string PrivateKey;
extern bool LoginAuth;
extern std::string UserRole;
extern int UserID;

void UpdateKey(const char*) {
    PrivateKey.clear();
}

std::string Login(const std::string& fields) {
    if (fields == "LO") {
        SetUsername("");
        UserRole = "";
        UserID = -1;
        LoginAuth = false;
        nlohmann::json resp = {
            { "success", false },
            { "message", "Logged out" }
        };
        return resp.dump();
    }
    std::string nick = GetConfiguredNickname();
    if (nick.empty()) {
        nick = "Player";
    }
    nlohmann::json d = nlohmann::json::parse(fields, nullptr, false);
    if (!d.is_discarded() && d.is_object()) {
        if (d.contains("Guest") && d["Guest"].is_string() && !d["Guest"].get<std::string>().empty()) {
            nick = d["Guest"].get<std::string>();
        } else if (d.contains("username") && d["username"].is_string() && !d["username"].get<std::string>().empty()) {
            nick = d["username"].get<std::string>();
        }
    }
    SetUsername(nick);
    UserRole = "USER";
    UserID = 1;
    LoginAuth = true;
    PublicKey.clear();
    info("Offline login as '" + nick + "'");
    nlohmann::json resp = {
        { "success", true },
        { "username", nick },
        { "role", UserRole },
        { "message", "Private fork offline login" }
    };
    return resp.dump();
}

void CheckLocalKey() {
    std::string nick = GetUsername();
    if (nick.empty()) {
        nick = GetConfiguredNickname();
        if (nick.empty()) {
            nick = "Player";
        }
        SetUsername(nick);
    }
    UserRole = "USER";
    UserID = 1;
    LoginAuth = true;
    PublicKey.clear();
    info("Offline auth active: nickname='" + nick + "'");
}
