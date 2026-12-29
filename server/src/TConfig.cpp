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

#include "Common.h"

#include "Env.h"
#include "Settings.h"
#include "TConfig.h"
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <iostream>
#include <istream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <type_traits>

// General
static constexpr std::string_view StrDebug = "Debug";
static constexpr std::string_view EnvStrDebug = "BEAMMP_DEBUG";
static constexpr std::string_view StrPrivate = "Private";
static constexpr std::string_view EnvStrPrivate = "BEAMMP_PRIVATE";
static constexpr std::string_view StrIP = "IP";
static constexpr std::string_view EnvStrIP = "BEAMMP_IP";
static constexpr std::string_view StrPort = "Port";
static constexpr std::string_view EnvStrPort = "BEAMMP_PORT";
static constexpr std::string_view StrMaxCars = "MaxCars";
static constexpr std::string_view EnvStrMaxCars = "BEAMMP_MAX_CARS";
static constexpr std::string_view StrMaxPlayers = "MaxPlayers";
static constexpr std::string_view EnvStrMaxPlayers = "BEAMMP_MAX_PLAYERS";
static constexpr std::string_view StrMap = "Map";
static constexpr std::string_view EnvStrMap = "BEAMMP_MAP";
static constexpr std::string_view StrName = "Name";
static constexpr std::string_view EnvStrName = "BEAMMP_NAME";
static constexpr std::string_view StrDescription = "Description";
static constexpr std::string_view EnvStrDescription = "BEAMMP_DESCRIPTION";
static constexpr std::string_view StrTags = "Tags";
static constexpr std::string_view EnvStrTags = "BEAMMP_TAGS";
static constexpr std::string_view StrResourceFolder = "ResourceFolder";
static constexpr std::string_view EnvStrResourceFolder = "BEAMMP_RESOURCE_FOLDER";
static constexpr std::string_view StrLogChat = "LogChat";
static constexpr std::string_view EnvStrLogChat = "BEAMMP_LOG_CHAT";
static constexpr std::string_view StrAllowGuests = "AllowGuests";
static constexpr std::string_view EnvStrAllowGuests = "BEAMMP_ALLOW_GUESTS";
static constexpr std::string_view StrInformationPacket = "InformationPacket";
static constexpr std::string_view EnvStrInformationPacket = "BEAMMP_INFORMATION_PACKET";
static constexpr std::string_view StrPassword = "Password";
static constexpr std::string_view EnvStrPassword = "BEAMMP_PASSWORD";

TEST_CASE("TConfig::TConfig") {
    const std::string CfgFile = "beammp_server_testconfig.toml";
    fs::remove(CfgFile);

    TConfig Cfg(CfgFile);

    CHECK(fs::file_size(CfgFile) != 0);

    std::string buf;
    {
        buf.resize(fs::file_size(CfgFile));
        auto fp = std::fopen(CfgFile.c_str(), "r");
        auto res = std::fread(buf.data(), 1, buf.size(), fp);
        if (res != buf.size()) {
            // IGNORE?
        }
        std::fclose(fp);
    }
    INFO("file contents are:", buf);

    const auto table = toml::parse(CfgFile);
    CHECK(table.at("General").is_table());

    fs::remove(CfgFile);
}

TConfig::TConfig(const std::string& ConfigFileName)
    : mConfigFileName(ConfigFileName) {
    Application::SetSubsystemStatus("Config", Application::Status::Starting);
    auto DisableConfig = Env::Get(Env::Key::PROVIDER_DISABLE_CONFIG).value_or("false");
    mDisableConfig = DisableConfig == "true" || DisableConfig == "1";
    if (!mDisableConfig && (!fs::exists(mConfigFileName) || !fs::is_regular_file(mConfigFileName))) {
        beammp_info("No config file found! Generating one...");
        CreateConfigFile();
    }
    if (!mFailed) {
        ParseFromFile(mConfigFileName);
    }
}

template <typename CommentsT>
void SetComment(CommentsT& Comments, const std::string& Comment) {
    Comments.clear();
    Comments.push_back(Comment);
}

/**
 * @brief Writes out the loaded application state into ServerConfig.toml
 *
 * This writes out the current state of application settings that are
 * applied to the server instance (i.e. the current application settings loaded in the server).
 * If the state of the application settings changes during runtime,
 * call this function whenever something about the config changes
 * whether it is in TConfig.cpp or the configuration file.
 */
void TConfig::FlushToFile() {
    // auto data = toml::parse<toml::preserve_comments>(mConfigFileName);
    auto data = toml::value {};
    data["General"][StrLogChat.data()] = Application::Settings.getAsBool(Settings::Key::General_LogChat);
    SetComment(data["General"][StrLogChat.data()].comments(), " Whether to log chat messages in the console / log");
    data["General"][StrDebug.data()] = Application::Settings.getAsBool(Settings::Key::General_Debug);
    data["General"][StrPrivate.data()] = Application::Settings.getAsBool(Settings::Key::General_Private);
    data["General"][StrInformationPacket.data()] = Application::Settings.getAsBool(Settings::Key::General_InformationPacket);
    SetComment(data["General"][StrInformationPacket.data()].comments(), " Unused in this private fork (kept for LuaAPI compatibility)");
    data["General"][StrAllowGuests.data()] = Application::Settings.getAsBool(Settings::Key::General_AllowGuests);
    SetComment(data["General"][StrAllowGuests.data()].comments(), " Whether to allow guests");
    data["General"][StrIP.data()] = Application::Settings.getAsString(Settings::Key::General_IP);
    SetComment(data["General"][StrIP.data()].comments(), " The IP address to bind the server to, this is NOT related to your public IP. Can be used if your machine has multiple network interfaces");
    data["General"][StrPort.data()] = Application::Settings.getAsInt(Settings::Key::General_Port);
    data["General"][StrName.data()] = Application::Settings.getAsString(Settings::Key::General_Name);
    SetComment(data["General"][StrTags.data()].comments(), " Add custom identifying tags to your server to make it easier to find. Format should be TagA,TagB,TagC. Note the comma seperation.");
    data["General"][StrTags.data()] = Application::Settings.getAsString(Settings::Key::General_Tags);
    data["General"][StrMaxCars.data()] = Application::Settings.getAsInt(Settings::Key::General_MaxCars);
    data["General"][StrMaxPlayers.data()] = Application::Settings.getAsInt(Settings::Key::General_MaxPlayers);
    data["General"][StrMap.data()] = Application::Settings.getAsString(Settings::Key::General_Map);
    data["General"][StrDescription.data()] = Application::Settings.getAsString(Settings::Key::General_Description);
    data["General"][StrResourceFolder.data()] = Application::Settings.getAsString(Settings::Key::General_ResourceFolder);
    data["General"][StrPassword.data()] = mPasswordFromEnv
        ? mFilePassword
        : Application::Settings.getAsString(Settings::Key::General_Password);
    SetComment(data["General"][StrPassword.data()].comments(), " Optional password required to join this server. Leave empty to disable.");
    std::stringstream Ss;
    Ss << "# This is the BeamMP Private Fork Server config file.\n"
          "# Optional Password can be set under [General] to restrict access.\n"
       << toml::format(data);
    const std::string tmpPath = mConfigFileName + ".tmp";
    auto File = std::fopen(tmpPath.c_str(), "wb");
    if (!File) {
        beammp_error("Failed to create/write to config file: " + GetPlatformAgnosticErrorString());
        throw std::runtime_error("Failed to create/write to config file");
    }
    auto Str = Ss.str();
    auto N = std::fwrite(Str.data(), sizeof(char), Str.size(), File);
    const bool writeOk = (N == Str.size()) && (std::fflush(File) == 0) && (std::ferror(File) == 0);
    const bool closeOk = (std::fclose(File) == 0);
    if (!writeOk || !closeOk) {
        std::error_code rmEc;
        fs::remove(tmpPath, rmEc);
        beammp_error("Failed to write to config temp file properly");
        throw std::runtime_error("Failed to write to config temp file");
    }
    std::error_code renameEc;
    fs::rename(tmpPath, mConfigFileName, renameEc);
    if (renameEc) {
        std::error_code rmEc;
        fs::remove(tmpPath, rmEc);
        beammp_errorf("Failed to atomically replace config file '{}': {}", mConfigFileName, renameEc.message());
        throw std::runtime_error("Failed to atomically replace config file");
    }
}

void TConfig::CreateConfigFile() {
    // build from old config Server.cfg
    if (mDisableConfig) {
        return;
    }
    FlushToFile();
}

// This arcane template magic is needed for using lambdas as overloaded visitors
// See https://en.cppreference.com/w/cpp/utility/variant/visit for reference
template <class... Ts>
struct overloaded : Ts... {
    using Ts::operator()...;
};
template <class... Ts>
overloaded(Ts...) -> overloaded<Ts...>;

void TConfig::TryReadValue(toml::value& Table, const std::string& Category, const std::string_view& Key, const std::string_view& Env, Settings::Key key) {
    if (!Env.empty()) {
        if (const char* envp = std::getenv(Env.data());
            envp != nullptr && std::strcmp(envp, "") != 0) {

            std::visit(
                overloaded {
                    [&envp, &key](std::string) {
                        Application::Settings.set(key, std::string(envp));
                    },
                    [&envp, &key, &Key](int) {
                        errno = 0;
                        char* end = nullptr;
                        const long val = std::strtol(envp, &end, 10);
                        if (errno != 0 || end == envp || *end != '\0'
                            || val < std::numeric_limits<int>::min() || val > std::numeric_limits<int>::max()) {
                            throw std::invalid_argument("Invalid integer value for env var of setting '" + std::string(Key) + "'");
                        }
                        Application::Settings.set(key, static_cast<int>(val));
                    },
                    [&envp, &key](bool) {
                        auto Str = std::string(envp);
                        Application::Settings.set(key, bool(Str == "1" || Str == "true"));
                    } },

                Application::Settings.get(key));
            return;
        }
    }

    std::visit([&Table, &Category, &Key, &key](auto&& arg) {
        using T = std::decay_t<decltype(arg)>;
        if constexpr (std::is_same_v<T, std::string>) {
            if (Table[Category.c_str()][Key.data()].is_string())
                Application::Settings.set(key, Table[Category.c_str()][Key.data()].as_string());
            else
                beammp_warnf("Value '{}.{}' has unexpected type, expected type 'string'", Category, Key);
        } else if constexpr (std::is_same_v<T, int>) {
            if (Table[Category.c_str()][Key.data()].is_integer()) {
                const auto rawVal = Table[Category.c_str()][Key.data()].as_integer();
                if (rawVal < std::numeric_limits<int>::min() || rawVal > std::numeric_limits<int>::max()) {
                    throw std::out_of_range("Value '" + Category + "." + std::string(Key) + "' is out of 32-bit integer range");
                }
                Application::Settings.set(key, static_cast<int>(rawVal));
            } else {
                beammp_warnf("Value '{}.{}' has unexpected type, expected type 'integer'", Category, Key);
            }
        } else if constexpr (std::is_same_v<T, bool>) {
            if (Table[Category.c_str()][Key.data()].is_boolean())
                Application::Settings.set(key, Table[Category.c_str()][Key.data()].as_boolean());
            else
                beammp_warnf("Value '{}.{}' has unexpected type, expected type 'boolean'", Category, Key);
        } else {
            throw std::logic_error { "Invalid type for config value during read attempt" };
        }
    },
        Application::Settings.get(key));
}

void TConfig::ParseFromFile(std::string_view name) {
    try {
        toml::value data {};
        if (!mDisableConfig) {
            data = toml::parse(name.data());
        }

        // GENERAL

        // Read into new Settings Singleton
        TryReadValue(data, "General", StrDebug, EnvStrDebug, Settings::Key::General_Debug);
        TryReadValue(data, "General", StrPrivate, EnvStrPrivate, Settings::Key::General_Private);
        TryReadValue(data, "General", StrInformationPacket, EnvStrInformationPacket, Settings::Key::General_InformationPacket);
        if (Env::Get(Env::Key::PROVIDER_PORT_ENV).has_value()) {
            TryReadValue(data, "General", StrPort, Env::Get(Env::Key::PROVIDER_PORT_ENV).value(), Settings::Key::General_Port);
        } else {
            TryReadValue(data, "General", StrPort, EnvStrPort, Settings::Key::General_Port);
        }
        if (Env::Get(Env::Key::PROVIDER_IP_ENV).has_value()) {
            TryReadValue(data, "General", StrIP, Env::Get(Env::Key::PROVIDER_IP_ENV).value(), Settings::Key::General_IP);
        } else {
            TryReadValue(data, "General", StrIP, EnvStrIP, Settings::Key::General_IP);
        }
        TryReadValue(data, "General", StrMaxCars, EnvStrMaxCars, Settings::Key::General_MaxCars);
        TryReadValue(data, "General", StrMaxPlayers, EnvStrMaxPlayers, Settings::Key::General_MaxPlayers);
        TryReadValue(data, "General", StrMap, EnvStrMap, Settings::Key::General_Map);
        TryReadValue(data, "General", StrName, EnvStrName, Settings::Key::General_Name);
        TryReadValue(data, "General", StrDescription, EnvStrDescription, Settings::Key::General_Description);
        TryReadValue(data, "General", StrTags, EnvStrTags, Settings::Key::General_Tags);
        TryReadValue(data, "General", StrResourceFolder, EnvStrResourceFolder, Settings::Key::General_ResourceFolder);
        TryReadValue(data, "General", StrLogChat, EnvStrLogChat, Settings::Key::General_LogChat);
        TryReadValue(data, "General", StrAllowGuests, EnvStrAllowGuests, Settings::Key::General_AllowGuests);
        mPasswordFromEnv = false;
        mFilePassword.clear();
        if (data.contains("General") && data.at("General").contains("Password") && data.at("General").at("Password").is_string()) {
            mFilePassword = data.at("General").at("Password").as_string();
        }
        const char* envPw = std::getenv(EnvStrPassword.data());
        if (envPw != nullptr && std::strcmp(envPw, "") != 0) {
            mPasswordFromEnv = true;
            Application::Settings.set(Settings::Key::General_Password, std::string(envPw));
        } else if (mDisableConfig || (data.contains("General") && data.at("General").contains("Password"))) {
            TryReadValue(data, "General", StrPassword, EnvStrPassword, Settings::Key::General_Password);
        }

        const int port = Application::Settings.getAsInt(Settings::Key::General_Port);
        if (port < 1 || port > 65535) {
            throw std::out_of_range("General.Port must be in range 1..65535");
        }
        const int maxPlayers = Application::Settings.getAsInt(Settings::Key::General_MaxPlayers);
        if (maxPlayers < 1) {
            throw std::out_of_range("General.MaxPlayers must be >= 1");
        }
        const int maxCars = Application::Settings.getAsInt(Settings::Key::General_MaxCars);
        if (maxCars < 0) {
            throw std::out_of_range("General.MaxCars must be >= 0");
        }

    } catch (const std::exception& err) {
        beammp_error("Error parsing config file value: " + std::string(err.what()));
        mFailed = true;
        Application::SetSubsystemStatus("Config", Application::Status::Bad);
        return;
    }

    // Update in any case
    if (!mDisableConfig) {
        FlushToFile();
    }
    Application::SetSubsystemStatus("Config", Application::Status::Good);
}

void TConfig::PrintDebug() {
    if (mDisableConfig) {
        beammp_debug("Provider turned off the generation and parsing of the ServerConfig.toml");
    }
    beammp_debug(std::string(StrDebug) + ": " + std::string(Application::Settings.getAsBool(Settings::Key::General_Debug) ? "true" : "false"));
    beammp_debug(std::string(StrPrivate) + ": " + std::string(Application::Settings.getAsBool(Settings::Key::General_Private) ? "true" : "false"));
    beammp_debug(std::string(StrInformationPacket) + ": " + std::string(Application::Settings.getAsBool(Settings::Key::General_InformationPacket) ? "true" : "false"));
    beammp_debug(std::string(StrPort) + ": " + std::to_string(Application::Settings.getAsInt(Settings::Key::General_Port)));
    beammp_debug(std::string(StrIP) + ": \"" + Application::Settings.getAsString(Settings::Key::General_IP) + "\"");
    beammp_debug(std::string(StrMaxCars) + ": " + std::to_string(Application::Settings.getAsInt(Settings::Key::General_MaxCars)));
    beammp_debug(std::string(StrMaxPlayers) + ": " + std::to_string(Application::Settings.getAsInt(Settings::Key::General_MaxPlayers)));
    beammp_debug(std::string(StrMap) + ": \"" + Application::Settings.getAsString(Settings::Key::General_Map) + "\"");
    beammp_debug(std::string(StrName) + ": \"" + Application::Settings.getAsString(Settings::Key::General_Name) + "\"");
    beammp_debug(std::string(StrDescription) + ": \"" + Application::Settings.getAsString(Settings::Key::General_Description) + "\"");
    beammp_debug(std::string(StrTags) + ": " + TagsAsPrettyArray());
    beammp_debug(std::string(StrLogChat) + ": \"" + (Application::Settings.getAsBool(Settings::Key::General_LogChat) ? "true" : "false") + "\"");
    beammp_debug(std::string(StrResourceFolder) + ": \"" + Application::Settings.getAsString(Settings::Key::General_ResourceFolder) + "\"");
    beammp_debug(std::string(StrAllowGuests) + ": \"" + (Application::Settings.getAsBool(Settings::Key::General_AllowGuests) ? "true" : "false") + "\"");
}

std::string TConfig::TagsAsPrettyArray() const {
    std::vector<std::string> TagsArray = {};
    SplitString(Application::Settings.getAsString(Settings::General_Tags), ',', TagsArray);
    if (TagsArray.empty()) {
        return "";
    }
    std::string Pretty = {};
    for (size_t i = 0; i < TagsArray.size() - 1; ++i) {
        Pretty += '\"' + TagsArray[i] + "\", ";
    }
    Pretty += '\"' + TagsArray.at(TagsArray.size() - 1) + "\"";
    return Pretty;
}
