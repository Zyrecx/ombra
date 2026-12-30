// A file an add-on names, kept inside its folder: its exe, its icon, a panel's pictures.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace ombra {

// `path` as a relative path inside the add-on's folder to a file of type `type` (".exe"): printable
// ASCII, no drive, no "." or ".." parts, no empty parts. '/' and '\' become the system's own. Null when it isn't one.
std::optional<std::string> AddonFilePath(std::string path, std::string_view type);

// An add-on's pictures are PNGs. The limits keep a stranger's file cheap to decode.
inline constexpr size_t   kAddonIconMaxBytes  = 512 * 1024;
inline constexpr uint32_t kAddonIconMaxPx     = 1024;  // each side
inline constexpr size_t   kAddonIconHeadBytes = 24;
// Judges a picture by its file's `size` and first kAddonIconHeadBytes (`head`), before anything
// decodes it. False with `error` (one sentence, about "icon").
bool CheckAddonIcon(const std::string& head, uint64_t size, std::string& error);  // square, too
bool CheckAddonPicture(const std::string& head, uint64_t size, std::string& error);  // a panel's: about "picture"

// The pictures running add-ons handed over (addon_pictures.h): <data_dir>\addon-pictures, and the file
// of one there by its name, "@" included.
// Each is a PNG or a JPEG, whichever its content says.
inline constexpr size_t kGivenPictureMaxBytes = 45 * 1024;  // in base64 it fits a message (kMaxApiMessageBytes)
// Judges one by its whole content, before anything decodes it. False with `error`, about "image".
bool CheckGivenPicture(const std::string& bytes, std::string& error);
std::wstring AddonPicturesDir();
std::wstring GivenPicturePath(const std::wstring& dir, const std::string& name);
// The file behind a layout's "picture": in `folder`, the add-on's, or one it handed over.
std::wstring PanelPicturePath(const std::wstring& folder, const std::string& picture);

}  // namespace ombra
