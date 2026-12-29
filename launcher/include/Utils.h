/*
 Copyright (C) 2024 BeamMP Ltd., BeamMP team and contributors.
 Licensed under AGPL-3.0 (or later), see <https://www.gnu.org/licenses/>.
 SPDX-License-Identifier: AGPL-3.0-or-later
*/

#pragma once
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <locale>
#include <map>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <regex>
#include <cstdint>
#include <cstring>
#include <string>
#include <variant>
#include <vector>
#include <array>
#include <cerrno>
#include <stdexcept>
#if defined(__linux__)
#include <sys/socket.h>
#include "linuxfixes.h"
#else
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#endif

#ifdef _WIN32
#define beammp_fs_string std::wstring
#define beammp_fs_char wchar_t
#define beammp_wide(str) L##str
#define beammp_stdout std::wcout
#else
#define beammp_fs_string std::string
#define beammp_fs_char char
#define beammp_wide(str) str
#define beammp_stdout std::cout
#endif

#include "Logger.h"

namespace Utils {
    inline std::vector<std::string> Split(const std::string& String, const std::string& delimiter) {
        std::vector<std::string> Val;
        size_t pos;
        std::string token, s = String;
        while ((pos = s.find(delimiter)) != std::string::npos) {
            token = s.substr(0, pos);
            if (!token.empty())
                Val.push_back(token);
            s.erase(0, pos + delimiter.length());
        }
        if (!s.empty())
            Val.push_back(s);
        return Val;
    }
    inline std::string ExpandEnvVars(const std::string& input) {
        std::string result;
        std::regex envPattern(R"(%([^%]+)%|\$([A-Za-z_][A-Za-z0-9_]*)|\$\{([^}]+)\})");

        std::sregex_iterator begin(input.begin(), input.end(), envPattern);
        std::sregex_iterator end;

        size_t lastPos = 0;

        for (auto it = begin; it != end; ++it) {
            const auto& match = *it;

            result.append(input, lastPos, match.position() - lastPos);

            std::string varName;
            if (match[1].matched) varName = match[1].str(); // %VAR%
            else if (match[2].matched) varName = match[2].str(); // $VAR
            else if (match[3].matched) varName = match[3].str(); // ${VAR}

            if (const char* envValue = std::getenv(varName.c_str())) {
                result.append(envValue);
            }

            lastPos = match.position() + match.length();
        }

        result.append(input, lastPos, input.length() - lastPos);

        return result;
    }
#ifdef _WIN32
    inline std::wstring ExpandEnvVars(const std::wstring& input) {
        std::wstring result;
        std::wregex envPattern(LR"(%([^%]+)%|\$([A-Za-z_][A-Za-z0-9_]*)|\$\{([^}]+)\})");

        std::wsregex_iterator begin(input.begin(), input.end(), envPattern);
        std::wsregex_iterator end;

        size_t lastPos = 0;

        for (auto it = begin; it != end; ++it) {
            const auto& match = *it;

            result.append(input, lastPos, match.position() - lastPos);

            std::wstring varName;
            assert(match.size() == 4 && "Input regex has incorrect amount of capturing groups");
            if (match[1].matched) varName = match[1].str(); // %VAR%
            else if (match[2].matched) varName = match[2].str(); // $VAR
            else if (match[3].matched) varName = match[3].str(); // ${VAR}

            if (const wchar_t* envValue = _wgetenv(varName.c_str())) {
                if (envValue != nullptr) {
                    result.append(envValue);
                }
            }

            lastPos = match.position() + match.length();
        }

        result.append(input, lastPos, input.length() - lastPos);

        return result;
    }
#endif
    inline std::map<std::string, std::variant<std::map<std::string, std::string>, std::string>> ParseINI(const std::string& contents) {
        std::map<std::string, std::variant<std::map<std::string, std::string>, std::string>> ini;

        auto trimSpaces = [](std::string& s) {
            size_t first = s.find_first_not_of(" \t");
            if (first == std::string::npos) {
                s.clear();
                return;
            }
            size_t last = s.find_last_not_of(" \t");
            s = s.substr(first, last - first + 1);
        };

        std::string currentSection;
        auto sections = Split(contents, "\n");

        for (size_t i = 0; i < sections.size(); i++) {
            std::string line = sections[i];
            while (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (line.empty() || line[0] == ';' || line[0] == '#')
                continue;

            auto invalidLineLog = [&]{
                debug("Invalid INI line: " + line);
                debug("Surrounding lines: \n" +
                    (i > 0 ? sections[i - 1] : "") + "\n" +
                    (i < sections.size() - 1 ? sections[i + 1] : ""));
            };

            if (line[0] == '[') {
                size_t closePos = line.find(']');
                if (closePos == std::string::npos) {
                    invalidLineLog();
                    continue;
                }
                currentSection = line.substr(1, closePos - 1);
                trimSpaces(currentSection);
                if (!currentSection.empty() && (!ini.contains(currentSection) || !std::holds_alternative<std::map<std::string, std::string>>(ini[currentSection]))) {
                    ini[currentSection] = std::map<std::string, std::string> {};
                }
            } else {
                size_t pos = line.find('=');
                if (pos == std::string::npos) {
                    invalidLineLog();
                    continue;
                }
                std::string key = line.substr(0, pos);
                std::string value = line.substr(pos + 1);
                trimSpaces(key);
                trimSpaces(value);
                if (key.empty()) {
                    invalidLineLog();
                    continue;
                }

                if (currentSection.empty()) {
                    ini[key] = value;
                } else {
                    if (!ini.contains(currentSection) || !std::holds_alternative<std::map<std::string, std::string>>(ini[currentSection])) {
                        ini[currentSection] = std::map<std::string, std::string> {};
                    }
                    std::get<std::map<std::string, std::string>>(ini[currentSection])[key] = value;
                }
            }
        }

        return ini;
    }

#ifdef _WIN32
    inline std::wstring ToWString(const std::string& s) {
        if (s.empty()) return std::wstring();

        int size_needed = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
        if (size_needed <= 0) {
            return L"";
        }

        std::wstring result(size_needed, 0);

        MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &result[0], size_needed);

        return result;
    }
    inline std::string FromWString(const std::wstring& w) {
        if (w.empty()) return std::string();

        int size_needed = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
        if (size_needed <= 0) {
            return "";
        }

        std::string result(static_cast<size_t>(size_needed), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), result.data(), size_needed, nullptr, nullptr);
        return result;
    }
    inline std::wstring QuoteWinArg(const std::wstring& arg) {
        if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
            return arg;
        }
        std::wstring out;
        out.push_back(L'"');
        size_t backslashes = 0;
        for (wchar_t ch : arg) {
            if (ch == L'\\') {
                ++backslashes;
            } else if (ch == L'"') {
                out.append(backslashes * 2 + 1, L'\\');
                out.push_back(L'"');
                backslashes = 0;
            } else {
                out.append(backslashes, L'\\');
                backslashes = 0;
                out.push_back(ch);
            }
        }
        out.append(backslashes * 2, L'\\');
        out.push_back(L'"');
        return out;
    }
#else
    inline std::string ToWString(const std::string& s) {
        return s;
    }
    inline std::string FromWString(const std::string& s) {
        return s;
    }
#endif
    inline std::string GetSha256HashReallyFastFile(const beammp_fs_string& filename) {
        EVP_MD_CTX* mdctx = nullptr;
        try {
            const EVP_MD* md = EVP_sha256();
            if (md == nullptr) {
                throw std::runtime_error("EVP_sha256() failed");
            }

            mdctx = EVP_MD_CTX_new();
            if (mdctx == nullptr) {
                throw std::runtime_error("EVP_MD_CTX_new() failed");
            }
            if (!EVP_DigestInit_ex2(mdctx, md, NULL)) {
                throw std::runtime_error("EVP_DigestInit_ex2() failed");
            }

            std::error_code ec;
            const uintmax_t rawFileSize = std::filesystem::file_size(filename, ec);
            if (ec) {
                throw std::runtime_error("file_size() failed: " + ec.message());
            }
            std::ifstream stream(filename, std::ios::binary);
            if (!stream.is_open()) {
                throw std::runtime_error("failed to open file");
            }

            const size_t FileSize = static_cast<size_t>(rawFileSize);
            size_t Read = 0;
            std::vector<char> Data;
            while (Read < FileSize) {
                Data.resize(std::min<size_t>(FileSize - Read, 1024 * 1024));
                stream.read(Data.data(), static_cast<std::streamsize>(Data.size()));
                const size_t RealDataSize = static_cast<size_t>(stream.gcount());
                if (RealDataSize == 0) {
                    break;
                }
                if (!EVP_DigestUpdate(mdctx, Data.data(), RealDataSize)) {
                    throw std::runtime_error("EVP_DigestUpdate() failed");
                }
                Read += RealDataSize;
            }
            if (stream.bad() || Read != FileSize) {
                throw std::runtime_error("incomplete read of file");
            }
            uint8_t sha256_value[EVP_MAX_MD_SIZE];
            unsigned int sha256_len = 0;
            if (!EVP_DigestFinal_ex(mdctx, sha256_value, &sha256_len)) {
                throw std::runtime_error("EVP_DigestFinal_ex() failed");
            }
            EVP_MD_CTX_free(mdctx);
            mdctx = nullptr;

            std::string result;
            result.reserve(sha256_len * 2);
            for (size_t i = 0; i < sha256_len; i++) {
                char buf[3];
                std::snprintf(buf, sizeof(buf), "%02x", sha256_value[i]);
                result += buf;
            }
            return result;
        } catch (const std::exception& e) {
            if (mdctx != nullptr) {
                EVP_MD_CTX_free(mdctx);
            }
            error(beammp_wide("Sha256 hashing of '") + filename + beammp_wide("' failed: ") + ToWString(e.what()));
            return "";
        }
    }
    inline std::string GetSha256HashReallyFast(const std::string& text, const beammp_fs_string& filename) {
        EVP_MD_CTX* mdctx = nullptr;
        try {
            const EVP_MD* md = EVP_sha256();
            if (md == nullptr) {
                throw std::runtime_error("EVP_sha256() failed");
            }

            mdctx = EVP_MD_CTX_new();
            if (mdctx == nullptr) {
                throw std::runtime_error("EVP_MD_CTX_new() failed");
            }
            if (!EVP_DigestInit_ex2(mdctx, md, NULL)) {
                throw std::runtime_error("EVP_DigestInit_ex2() failed");
            }

            if (!EVP_DigestUpdate(mdctx, text.data(), text.size())) {
                throw std::runtime_error("EVP_DigestUpdate() failed");
            }

            uint8_t sha256_value[EVP_MAX_MD_SIZE];
            unsigned int sha256_len = 0;
            if (!EVP_DigestFinal_ex(mdctx, sha256_value, &sha256_len)) {
                throw std::runtime_error("EVP_DigestFinal_ex() failed");
            }
            EVP_MD_CTX_free(mdctx);
            mdctx = nullptr;

            std::string result;
            result.reserve(sha256_len * 2);
            for (size_t i = 0; i < sha256_len; i++) {
                char buf[3];
                std::snprintf(buf, sizeof(buf), "%02x", sha256_value[i]);
                result += buf;
            }
            return result;
        } catch (const std::exception& e) {
            if (mdctx != nullptr) {
                EVP_MD_CTX_free(mdctx);
            }
            error(beammp_wide("Sha256 hashing of '") + filename + beammp_wide("' failed: ") + ToWString(e.what()));
            return "";
        }
    }

    template<typename T>
    inline std::vector<char> PrependHeader(const T& data) {
        std::vector<char> size_buffer(4);
        uint32_t len = static_cast<uint32_t>(data.size());
        std::memcpy(size_buffer.data(), &len, 4);
        std::vector<char> buffer;
        buffer.reserve(size_buffer.size() + data.size());
        buffer.insert(buffer.begin(), size_buffer.begin(), size_buffer.end());
        buffer.insert(buffer.end(), data.begin(), data.end());
        return buffer;
    }

    inline bool SendExact(SOCKET socket, const char* src, size_t totalBytes) {
        size_t offset = 0;
        while (offset < totalBytes) {
            int chunk = static_cast<int>(std::min<size_t>(totalBytes - offset, 1024 * 1024));
            int n = send(socket, src + offset, chunk, 0);
            if (n <= 0) {
                return false;
            }
            offset += static_cast<size_t>(n);
        }
        return true;
    }

    inline void RecvExact(SOCKET socket, char* dst, size_t totalBytes, const char* what) {
        size_t offset = 0;
        while (offset < totalBytes) {
            int chunk = static_cast<int>(std::min<size_t>(totalBytes - offset, 1024 * 1024));
            int n = recv(socket, dst + offset, chunk, 0);
            if (n < 0) {
                throw std::runtime_error(std::string("recv() of ") + what + " failed: " + std::to_string(WSAGetLastError()));
            } else if (n == 0) {
                throw std::runtime_error("Game disconnected");
            }
            offset += static_cast<size_t>(n);
        }
    }

    inline uint32_t RecvHeader(SOCKET socket) {
        std::array<uint8_t, sizeof(uint32_t)> header_buffer {};
        RecvExact(socket, reinterpret_cast<char*>(header_buffer.data()), header_buffer.size(), "header");
        uint32_t header = 0;
        std::memcpy(&header, header_buffer.data(), sizeof(header));
        return header;
    }

    /// Throws!!!
    inline void ReceiveFromGame(SOCKET socket, std::vector<char>& out_data) {
        constexpr uint32_t kMaxGamePacketSize = 100 * 1024 * 1024; // 100 MB
        auto header = RecvHeader(socket);
        if (header > kMaxGamePacketSize) {
            throw std::runtime_error("Game packet header exceeds 100 MB limit: " + std::to_string(header));
        }
        out_data.resize(header);
        if (header == 0) {
            return;
        }
        RecvExact(socket, out_data.data(), out_data.size(), "data");
    }
};
