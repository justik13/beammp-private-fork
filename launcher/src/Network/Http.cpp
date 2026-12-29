/*
 Copyright (C) 2024 BeamMP Ltd., BeamMP team and contributors.
 Licensed under AGPL-3.0 (or later), see <https://www.gnu.org/licenses/>.
 SPDX-License-Identifier: AGPL-3.0-or-later
*/


#include "Http.h"
#include <Logger.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#endif
#include <curl/curl.h>
#include <curl/easy.h>
#include <limits>
#include <memory>

static constexpr size_t kMaxHttpResponseBytes = 64 * 1024 * 1024;

static size_t CurlWriteCallback(void* contents, size_t size, size_t nmemb, void* userp) {
    if (nmemb != 0 && size > std::numeric_limits<size_t>::max() / nmemb) {
        return 0;
    }
    const size_t total = size * nmemb;
    std::string* Result = reinterpret_cast<std::string*>(userp);
    if (Result->size() > kMaxHttpResponseBytes || total > kMaxHttpResponseBytes - Result->size()) {
        return 0;
    }
    Result->append(reinterpret_cast<const char*>(contents), total);
    return total;
}

std::string HTTP::Get(const std::string& IP, long timeoutSec) {
    if (IP.rfind("https://", 0) != 0) {
        error("HTTP::Get rejected non-HTTPS URL: " + IP);
        return "";
    }
    std::string Ret;
    static thread_local std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), &curl_easy_cleanup);
    if (!curl) {
        error("Curl easy init failed");
        return "";
    }

    CURL* handle = curl.get();
    char errbuf[CURL_ERROR_SIZE] {};
    curl_easy_reset(handle);
    curl_easy_setopt(handle, CURLOPT_URL, IP.c_str());
    curl_easy_setopt(handle, CURLOPT_USERAGENT, "BeamMP-Private-Fork/1.1");
    curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, CurlWriteCallback);
    curl_easy_setopt(handle, CURLOPT_WRITEDATA, static_cast<void*>(&Ret));
    curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(handle, CURLOPT_TIMEOUT, timeoutSec);
    curl_easy_setopt(handle, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(handle, CURLOPT_MAXREDIRS, 5L);
#ifdef CURLOPT_PROTOCOLS_STR
    curl_easy_setopt(handle, CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(handle, CURLOPT_REDIR_PROTOCOLS_STR, "https");
#else
    curl_easy_setopt(handle, CURLOPT_PROTOCOLS, CURLPROTO_HTTPS);
    curl_easy_setopt(handle, CURLOPT_REDIR_PROTOCOLS, CURLPROTO_HTTPS);
#endif
    curl_easy_setopt(handle, CURLOPT_ERRORBUFFER, errbuf);
    CURLcode res = curl_easy_perform(handle);
    if (res != CURLE_OK) {
        error("GET to " + IP + " failed: " + std::string(curl_easy_strerror(res)));
        if (errbuf[0] != '\0') {
            error("Curl error: " + std::string(errbuf));
        }
        return "";
    }
    long httpCode = 0;
    curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &httpCode);
    if (httpCode < 200 || httpCode >= 300) {
        error("GET to " + IP + " returned HTTP " + std::to_string(httpCode));
        return "";
    }
    char* effUrl = nullptr;
    if (curl_easy_getinfo(handle, CURLINFO_EFFECTIVE_URL, &effUrl) == CURLE_OK && effUrl != nullptr) {
        std::string finalUrl(effUrl);
        const bool trusted = finalUrl.rfind("https://api.github.com/", 0) == 0
            || finalUrl.rfind("https://github.com/", 0) == 0
            || finalUrl.rfind("https://objects.githubusercontent.com/", 0) == 0
            || finalUrl.rfind("https://release-assets.githubusercontent.com/", 0) == 0
            || finalUrl.rfind("https://raw.githubusercontent.com/", 0) == 0;
        if (!trusted) {
            error("HTTP::Get rejected untrusted redirect target: " + finalUrl);
            return "";
        }
    }
    return Ret;
}
