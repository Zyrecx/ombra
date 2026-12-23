// A developer's own add-on (spec-addons "Manifest" > Local install): a folder on their disk,
// linked while the Developer switch (`developer.addons`) is on.
//
// The folder stays where it is and is never run in place: each run starts from a fresh copy in
// `<data_dir>\addon-dev\run\<id>\`, so a build can overwrite the folder while the add-on runs, the
// sandbox's read grant lands on the copy and never on the developer's tree, and the run goes
// through the same launch as an installed add-on. Its manifest is read again at every run, so a
// rebuilt add-on is picked up without linking it again.
//
// Allowing one binds to its scopes and access, not to its entry's hash (it changes with every
// build): it is asked again only when those grow. It has no crash strikes and no deadline for its
// frame answers (a breakpoint holds it), and its last run's log is kept for the developer.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace ombra {

// A copy bigger than this, or with more files, is refused: the folder is likely a whole build tree.
inline constexpr uint64_t kAddonDevCopyMaxBytes = 512ull * 1024 * 1024;
inline constexpr size_t   kAddonDevCopyMaxFiles = 4096;
inline constexpr size_t   kAddonDevLinksMax     = 32;

// Why nothing links or runs with the switch off. The switch has no control until the Add-ons page
// draws it, so this names the config key.
inline constexpr const char* kAddonDevOffError =
    "add-on development is off: set \"developer.addons\": true in %APPDATA%\\Ombra\\config.json, then restart Ombra";

struct AddonDevLink {
    std::string  id;      // the manifest's id when it was linked
    std::wstring folder;  // absolute
};

// `<data_dir>\addon-dev`, or empty when data_dir is unresolvable. Outside the add-ons root, which
// is scanned for `<id>\<version>` folders.
std::wstring AddonDevRoot();
// Where add-on `id`'s runs start from: `<AddonDevRoot>\run\<id>`.
std::wstring AddonDevSlot(const std::string& id);

std::vector<AddonDevLink> LoadAddonDevLinks();  // empty when missing or unreadable
bool                      SaveAddonDevLinks(const std::vector<AddonDevLink>& links);

enum class AddonFolderSource {
    kDeveloper,  // a developer's own folder: a linked file is copied from what it points to, a linked folder skipped
    kInstall,    // a folder the user installs from: any link or hard-linked file refuses the copy
    kBundled,    // an add-on that comes with Ombra (AddonRunSlot): links as for a developer's
};

// Replaces what is in `slot` with a copy of `from`'s files and folders, links handled as `source`
// says. The slot folder itself is kept, so the sandbox's grant on it holds for what is copied in.
// False with `error` (one sentence) when `from` is too big, holds a link it may not, or a file
// can't be copied. All share the size caps above.
bool CopyAddonFolder(const std::wstring& from, const std::wstring& slot, AddonFolderSource source, std::string& error);

}  // namespace ombra
