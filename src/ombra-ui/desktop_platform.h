// What desktop.cpp asks of the system, once the sink has let it through.
#pragma once

#include "ombra-ui/desktop.h"

#include <functional>
#include <string>

#ifndef _WIN32
typedef struct _GFile GFile;
#endif

namespace ombra_ui::desktop_detail {

void ShowFileInFolder(const std::wstring& path);
void OpenFolder(const std::wstring& dir);
void OpenWebPage(const std::wstring& url);
void OpenTextFile(const std::wstring& path);
bool CopyFileToClipboard(const std::wstring& path, void* owner);
bool CopyTextToClipboard(const std::wstring& text, void* owner);
void OpenDecoderStore(bool hevc);
bool OpenRansomwareProtection();
void PickFolder(const std::wstring& initial, void* owner, std::function<void(const std::wstring&)> picked,
                std::function<void(FolderRefused)> refused);
#ifndef _WIN32
// The folder a dialog answered with, as the path Ombra keeps; "" and `why` when it can't be one.
std::wstring FolderPath(GFile* folder, FolderRefused& why);
#endif

}  // namespace ombra_ui::desktop_detail
