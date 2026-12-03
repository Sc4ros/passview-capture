#pragma once

#include <windows.h>

#include <optional>
#include <string>
#include <vector>

namespace pv {

struct AudioDeviceInfo {
    std::wstring id;   // IMMDevice id
    std::wstring name; // "Interface audionumérique (UGREEN 25854)"
    std::optional<GUID> container; // physical device it belongs to
    bool isDefault = false;
};

// Active endpoints. COM must be initialized on the calling thread.
std::vector<AudioDeviceInfo> EnumerateAudioDevices(bool capture);

// Container ID of a video capture device (Media Foundation symbolic link): the audio
// input of a capture card shares it, which is how PassView finds the card's sound.
std::optional<GUID> ContainerIdForVideoLink(const std::wstring& symbolicLink);

// Picks the card's audio input among `inputs`: same container first, then name match.
const AudioDeviceInfo* FindCardAudioInput(const std::vector<AudioDeviceInfo>& inputs, const std::wstring& videoLink,
    const std::wstring& videoName);

} // namespace pv
