#include "app/UpdateCheck.h"

#include <nlohmann/json.hpp>

#include <array>
#include <charconv>
#include <optional>
#include <vector>

#include "util/Log.h"
#include "util/Strings.h"
#include "util/Threading.h"

namespace pv {
namespace {

constexpr wchar_t kHost[] = L"api.github.com";
constexpr wchar_t kPath[] = L"/repos/Sc4ros/passview-capture/releases/latest";
constexpr int kTimeoutMs = 4000; // per step: name lookup, connection, sending, answer
constexpr size_t kMaxAnswer = 1 << 20; // the answer is a few KB

// "1.2.1" (or "v1.2.1") -> {1, 2, 1}; nothing for anything else.
std::optional<std::array<int, 3>> ParseVersion(std::string_view s)
{
    if (!s.empty() && (s[0] == 'v' || s[0] == 'V')) s.remove_prefix(1);
    std::array<int, 3> v{};
    for (int i = 0; i < 3; ++i) {
        const char* end = s.data() + s.size();
        auto [p, ec] = std::from_chars(s.data(), end, v[i]);
        if (ec != std::errc() || p == s.data() || v[i] < 0) return std::nullopt;
        s.remove_prefix(static_cast<size_t>(p - s.data()));
        if (i < 2) {
            if (s.empty() || s[0] != '.') return std::nullopt;
            s.remove_prefix(1);
        }
    }
    if (!s.empty()) return std::nullopt; // "1.2.1-beta" and the like: not offered
    return v;
}

} // namespace

UpdateCheck::~UpdateCheck()
{
    if (thread_.joinable()) thread_.join();
}

void UpdateCheck::Start()
{
    if (thread_.joinable()) return;
    thread_ = std::thread([this] { Run(); });
}

bool UpdateCheck::TakeNewVersion(std::string& version)
{
    std::lock_guard lock(mutex_);
    if (taken_ || found_.empty()) return false;
    taken_ = true;
    version = found_;
    return true;
}

std::wstring UpdateCheck::ReleasePage(const std::string& version)
{
    if (!ParseVersion(version)) return L"https://github.com/Sc4ros/passview-capture/releases";
    return L"https://github.com/Sc4ros/passview-capture/releases/tag/v" + Wide(version);
}

bool UpdateCheck::IsNewer(const std::string& tag, const std::string& current)
{
    const auto a = ParseVersion(tag), b = ParseVersion(current);
    return a && b && *a > *b;
}

void UpdateCheck::Run()
{
    SetCurrentThreadName(L"PassView update check");
    const std::string current = PASSVIEW_VERSION;
    const std::wstring agent = L"PassView/" + Wide(current);

    HINTERNET session = WinHttpOpen(agent.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return;
    WinHttpSetTimeouts(session, kTimeoutMs, kTimeoutMs, kTimeoutMs, kTimeoutMs);

    std::string body;
    DWORD status = 0;
    HINTERNET connect = WinHttpConnect(session, kHost, INTERNET_DEFAULT_HTTPS_PORT, 0);
    HINTERNET request = connect ? WinHttpOpenRequest(connect, L"GET", kPath, nullptr, WINHTTP_NO_REFERER,
                                      WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)
                                : nullptr;
    if (request && WinHttpSendRequest(request, L"Accept: application/vnd.github+json\r\n", static_cast<DWORD>(-1),
                       WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(request, nullptr)) {
        DWORD size = sizeof(status);
        WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
            &status, &size, WINHTTP_NO_HEADER_INDEX);
        DWORD avail = 0;
        while (status == 200 && WinHttpQueryDataAvailable(request, &avail) && avail > 0 && body.size() < kMaxAnswer) {
            std::vector<char> buf(avail);
            DWORD read = 0;
            if (!WinHttpReadData(request, buf.data(), avail, &read) || read == 0) break;
            body.append(buf.data(), read);
        }
    }
    if (request) WinHttpCloseHandle(request);
    if (connect) WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);

    if (status != 200) {
        log::Info("Nouvelle version: vérification impossible pour l'instant ({})",
            status ? "réponse " + std::to_string(status) : "pas de connexion");
        return;
    }
    const nlohmann::json j = nlohmann::json::parse(body, nullptr, /*allow_exceptions=*/false);
    if (!j.is_object() || !j.contains("tag_name") || !j["tag_name"].is_string()) return;
    if (j.value("draft", false) || j.value("prerelease", false)) return;
    std::string tag = j["tag_name"].get<std::string>();
    if (!IsNewer(tag, current)) {
        log::Info("Nouvelle version: aucune, {} est la dernière", current);
        return;
    }
    if (tag[0] == 'v' || tag[0] == 'V') tag.erase(0, 1);
    log::Info("Nouvelle version disponible: {} (installée: {})", tag, current);
    std::lock_guard lock(mutex_);
    found_ = tag;
}

} // namespace pv
