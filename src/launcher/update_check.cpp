#include "update_check.h"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <cwctype>
#include <vector>

#include <windows.h>
#include <winhttp.h>

#include "../json.h"
#include "../lang.h"
#include "launch_plan.h"

namespace simqvfr::launcher {
namespace {

// The version's leading numbers: up to the first character that is neither a digit nor a dot (after a "v").
std::vector<int> numbers(const std::wstring& version) {
    std::vector<int> out;
    size_t i = 0;
    while (i < version.size() && (std::iswspace(version[i]) || version[i] == L'v' || version[i] == L'V'))
        ++i;
    while (i < version.size() && std::iswdigit(version[i])) {  // none for "dev" and the like
        int n = 0;
        while (i < version.size() && std::iswdigit(version[i]))
            n = n * 10 + (version[i++] - L'0');
        out.push_back(n);
        if (i < version.size() && version[i] == L'.')
            ++i;
        else
            break;
    }
    // An older dated nightly ("1.3.0-nightly.20261124"; now "2.0.0-nightly", numbered by hand): its date as one more
    // number. Only right after the numbers, so "-beta" and the commit in brackets still end them.
    static constexpr wchar_t kNightly[] = L"-nightly.";
    constexpr size_t kNightlyLength = std::size(kNightly) - 1;
    if (!out.empty() && version.compare(i, kNightlyLength, kNightly) == 0) {
        size_t j = i + kNightlyLength;
        int n = 0;
        const size_t start = j;
        while (j < version.size() && std::iswdigit(version[j]) && j - start < 9)
            n = n * 10 + (version[j++] - L'0');
        if (j > start) {
            out.push_back(n);
            // A second nightly of the same day ("1.3.0-nightly.20261124.2"): its count as one more number.
            if (j + 1 < version.size() && version[j] == L'.' && std::iswdigit(version[j + 1])) {
                int count = 0;
                const size_t from = ++j;
                while (j < version.size() && std::iswdigit(version[j]) && j - from < 4)
                    count = count * 10 + (version[j++] - L'0');
                out.push_back(count);
            }
        }
    }
    return out;
}

}  // namespace

Channel channel_named(const char* name) {
    return name && _stricmp(name, "nightly") == 0 ? Channel::Nightly : Channel::Stable;
}

const char* package_prefix(Channel channel) { return channel == Channel::Nightly ? "sqvfr-nightly-" : "sim-qvfr-"; }

bool known_version(const std::wstring& version) { return !numbers(version).empty(); }

bool skipped_release(const std::wstring& tag, const std::wstring& skip) {
    return known_version(tag) && known_version(skip) && compare_versions(tag, skip) == 0;
}

int compare_versions(const std::wstring& a, const std::wstring& b) {
    const std::vector<int> x = numbers(a), y = numbers(b);
    if (x.empty() || y.empty())
        return 0;
    for (size_t i = 0; i < std::max(x.size(), y.size()); ++i) {
        const int p = i < x.size() ? x[i] : 0, q = i < y.size() ? y[i] : 0;
        if (p != q)
            return p < q ? -1 : 1;
    }
    return 0;
}

namespace {

// The release's package for `channel`: its "sim-qvfr-<version>.zip" (stable) or "sqvfr-nightly-<version>.zip" (nightly)
// asset with the SHA-256 GitHub gives it; null for none.
const json::Value* package_zip(const json::Value& release, Channel channel) {
    const std::string prefix = package_prefix(channel);
    const json::Value* assets = release.find("assets");
    if (!assets || assets->type != json::Value::Type::Array)
        return nullptr;
    for (const json::Value& a : assets->items) {
        const std::string name = a.string_at("name"), digest = a.string_at("digest");
        const json::Value* size = a.find("size");
        if (name.rfind(prefix, 0) == 0 && name.size() >= 4 && name.compare(name.size() - 4, 4, ".zip") == 0 &&
            digest.rfind("sha256:", 0) == 0 && size && size->type == json::Value::Type::Number)
            return &a;
    }
    return nullptr;
}

}  // namespace

bool trusted_release_page(const std::wstring& url) {
    const size_t prefix = std::size(kReleasePagePrefix) - 1;
    if (url.size() <= prefix || url.size() > 512 || url.compare(0, prefix, kReleasePagePrefix) != 0 ||
        url.find(L"..") != std::wstring::npos)
        return false;
    // The path after the prefix: tag pages ("tag/v1.1.1-beta") and "latest"; no '%', '?', '#', '\\' or quotes.
    return std::all_of(url.begin() + static_cast<std::ptrdiff_t>(prefix), url.end(), [](wchar_t c) {
        return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9') || c == L'-' ||
               c == L'_' || c == L'.' || c == L'/' || c == L'+';
    });
}

bool newest_release(const std::string& text, Release& release, Channel channel) {
    json::Value root;
    if (!json::parse(text, root) || root.type != json::Value::Type::Array)
        return false;
    // GitHub lists them newest first; the highest version wins all the same (a release edited later moves up).
    // Only releases with a Sim-QVFR package count: the repository's older ace-quadview alphas (2026.11.x tags,
    // ace-quadview-*.zip) would otherwise outrank 1.0.0 and offer a downgrade.
    const json::Value *best = nullptr, *bestZip = nullptr;
    for (const json::Value& r : root.items) {
        const json::Value* draft = r.find("draft");
        if (r.type != json::Value::Type::Object || (draft && draft->boolean) || r.string_at("tag_name").empty())
            continue;
        // The rolling unsigned build (CI's nightly-unsigned pre-release) is for downloading by hand only: never offered,
        // whatever its assets are named.
        if (r.string_at("tag_name") == kUnsignedNightlyTag)
            continue;
        const json::Value* zip = package_zip(r, channel);
        if (zip && (!best || compare_versions(widen(r.string_at("tag_name")), widen(best->string_at("tag_name"))) > 0)) {
            best = &r;
            bestZip = zip;
        }
    }
    if (!best)
        return false;
    release = {widen(best->string_at("tag_name")), widen(best->string_at("html_url"))};
    release.zipUrl = bestZip->string_at("browser_download_url");
    release.zipSha256 = bestZip->string_at("digest").substr(7);
    release.zipSize = std::strtoull(bestZip->find("size")->text.c_str(), nullptr, 10);
    return true;
}

bool fetch_releases(std::string& body, std::wstring& error, const wchar_t* path, int timeoutMs) {
    body.clear();
    HINTERNET session = WinHttpOpen(L"sim-qvfr-launcher", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    HINTERNET connect = session ? WinHttpConnect(session, kReleasesApiHost, INTERNET_DEFAULT_HTTPS_PORT, 0) : nullptr;
    HINTERNET request = connect ? WinHttpOpenRequest(connect, L"GET", path, nullptr, WINHTTP_NO_REFERER,
                                                     WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)
                                : nullptr;
    bool ok = false;
    if (request) {
        WinHttpSetTimeouts(request, timeoutMs, timeoutMs, timeoutMs, timeoutMs * 2);
        const wchar_t* headers = L"Accept: application/vnd.github+json\r\n";
        DWORD status = 0, size = sizeof(status);
        if (WinHttpSendRequest(request, headers, static_cast<DWORD>(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(request, nullptr) &&
            WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                                &status, &size, WINHTTP_NO_HEADER_INDEX)) {
            for (DWORD available = 0; WinHttpQueryDataAvailable(request, &available) && available > 0;) {
                std::string chunk(available, '\0');
                DWORD read = 0;
                if (!WinHttpReadData(request, chunk.data(), available, &read))
                    break;
                body.append(chunk.data(), read);
                if (body.size() > 4 * 1024 * 1024)  // not a releases list
                    break;
            }
            ok = status == 200;
            if (!ok)
                error = lang::trf(L"GitHub answered {status}", {{L"status", std::to_wstring(status)}});
        } else {
            error = lang::trf(L"GitHub could not be reached (error {code})",
                              {{L"code", std::to_wstring(GetLastError())}});
        }
    } else {
        error = lang::tr(L"GitHub could not be reached");
    }
    if (request)
        WinHttpCloseHandle(request);
    if (connect)
        WinHttpCloseHandle(connect);
    if (session)
        WinHttpCloseHandle(session);
    return ok;
}

}  // namespace simqvfr::launcher
