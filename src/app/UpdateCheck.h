#pragma once

#include <windows.h>
#include <winhttp.h>

#include <mutex>
#include <string>
#include <thread>

namespace pv {

// Asks GitHub once, in the background, whether a newer PassView release exists:
// GET https://api.github.com/repos/Sc4ros/passview-capture/releases/latest (public API, no
// account). The request carries nothing but a "PassView/<version>" user agent: no identifier,
// no settings. Any failure (offline, firewall, rate limit, odd answer) is silent.
class UpdateCheck {
public:
    UpdateCheck() = default;
    UpdateCheck(const UpdateCheck&) = delete;
    UpdateCheck& operator=(const UpdateCheck&) = delete;
    // Waits for a request still running. WinHTTP offers no safe way to abort a blocking request
    // from another thread, so each step has a 4 s time-out (the window is long gone by then).
    ~UpdateCheck();

    void Start();
    // True once, when the check found a newer release: its version ("1.2.1").
    bool TakeNewVersion(std::string& version);

    // The release page of a version found by the check (built here, never taken from the answer).
    static std::wstring ReleasePage(const std::string& version);
    // "v1.2.1" or "1.2.1" newer than "1.2.0"? Anything but plain X.Y.Z (pre-releases...) is not.
    static bool IsNewer(const std::string& tag, const std::string& current);

private:
    void Run();

    std::thread thread_;
    std::mutex mutex_;
    std::string found_;
    bool taken_ = false;
};

} // namespace pv
