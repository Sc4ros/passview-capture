#include "util/HResult.h"

#include <format>

#include "util/Strings.h"

namespace pv {

std::string HrToString(HRESULT hr)
{
    wchar_t* text = nullptr;
    DWORD len = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, static_cast<DWORD>(hr), 0, reinterpret_cast<LPWSTR>(&text), 0, nullptr);

    if (len == 0) {
        // Media Foundation errors (MF_E_*) live in mferror.dll's message table.
        static HMODULE mferror = LoadLibraryExW(L"mferror.dll", nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (mferror) {
            len = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_HMODULE | FORMAT_MESSAGE_IGNORE_INSERTS,
                mferror, static_cast<DWORD>(hr), 0, reinterpret_cast<LPWSTR>(&text), 0, nullptr);
        }
    }

    std::wstring msg = (len && text) ? std::wstring(text, len) : std::wstring();
    if (text) LocalFree(text);
    while (!msg.empty() && (msg.back() == L'\r' || msg.back() == L'\n' || msg.back() == L' ')) msg.pop_back();

    return std::format("0x{:08X} {}", static_cast<uint32_t>(hr), msg.empty() ? "(erreur inconnue)" : Utf8(msg));
}

} // namespace pv
