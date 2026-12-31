#include "ombra-ui/panel_board.h"

#include "ombra-ui/popup_curve.h"
#include "ombra/addon_path.h"
#include "ombra/files.h"
#include "ombra/json.h"
#include "ombra/log.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <optional>
#include <utility>

namespace ombra_ui {

namespace {

constexpr unsigned kPicturePx  = 256;  // the long side a picture is kept at
constexpr size_t   kRefusedMax = 64;

bool PictureAllowed(const std::wstring& path) {
    const std::filesystem::path given_dir = ombra::AddonPicturesDir();
    const bool                  given     = !given_dir.empty() && std::filesystem::path(path).parent_path() == given_dir;
    std::string                 error     = "it can't be opened";
    bool                        ok        = false;
    // Not a DiskFile: that refuses one a program still has open for writing.
    std::ifstream file(std::filesystem::path(path), std::ios::binary);
    if (const auto facts = file ? ombra::LookAtFile(path) : std::nullopt) {
        std::string head(given ? ombra::kGivenPictureMaxBytes + 1 : ombra::kAddonIconHeadBytes, '\0');
        file.read(head.data(), static_cast<std::streamsize>(head.size()));
        if (!file.bad()) {
            head.resize(static_cast<size_t>(file.gcount()));
            ok = given ? ombra::CheckGivenPicture(head, error) : ombra::CheckAddonPicture(head, facts->bytes, error);
        }
    }
    if (!ok) ombra::Log::Warn("panels: %ls isn't shown: %s", path.c_str(), error.c_str());
    return ok;
}

}  // namespace

bool PanelCard::Moving(double now_ms) const { return (from.x || from.y) && now_ms < since_ms + kPopupEnterSec * 1000; }

PixelRect PanelCard::Now(double now_ms) const {
    const float left = CurveAt(1, 0, kPopupEnterSec, /*ease_out=*/true, (now_ms - since_ms) / 1000);
    return Moved(at, ToPixel(static_cast<float>(from.x) * left), ToPixel(static_cast<float>(from.y) * left));
}

std::shared_ptr<const FileIcon> PanelBoard::Load(const std::wstring& path) {
    const std::optional<ombra::FileFacts> file = ombra::LookAtFile(path);
    // One an add-on handed over goes with its run, while the HUD editor can still show the panel.
    if (!file)
        if (const auto had = pictures_.find(path); had != pictures_.end()) return had->second.icon;
    const uint64_t size    = file ? file->bytes : 0;
    const int64_t  written = file ? file->written_ns : 0;
    const auto [it, added] = pictures_.try_emplace(path);
    Picture& p             = it->second;
    if (added || p.size != size || p.written != written)
        p = {size, written, PictureAllowed(path) ? std::make_shared<const FileIcon>(LoadFileIcon(path, kPicturePx)) : nullptr};
    return p.icon;
}

void PanelBoard::Set(const ombra::PanelFeed& feed) {
    std::vector<Panel> next;
    for (const ombra::PanelFeed::Item& item : feed.panels) {
        auto old = std::find_if(panels_.begin(), panels_.end(), [&](const Panel& p) {
            return p.view && p.item.addon == item.addon && p.item.id == item.id;
        });
        Panel panel;
        if (old != panels_.end() && old->item.dir == item.dir && ombra::JsonEquals(old->item.panel, item.panel) &&
            old->item.scale == item.scale && old->item.opacity == item.opacity &&
            old->item.content_opacity == item.content_opacity) {
            panel = std::move(*old);
        } else {
            std::string error;
            auto        layout = ombra::ParsePanelLayout(item.panel, error);
            if (!layout) {  // the engine checked it already
                ombra::Log::Warn("panels: %s/%s isn't shown: %s", item.addon.c_str(), item.id.c_str(), error.c_str());
                continue;
            }
            if (item.opacity) SetCardOpacity(*layout, *item.opacity);
            if (item.content_opacity) layout->root.opacity = *item.content_opacity;
            // The same view: a button stays under the pointer.
            panel.view = old != panels_.end() ? std::move(old->view) : std::make_unique<PanelView>();
            panel.view->Set(std::move(*layout), [&](const std::string& path) {
                return Load(ombra::PanelPicturePath(item.dir, path));
            });
            panel.revision = ++revisions_;
        }
        panel.item = item;
        next.push_back(std::move(panel));
    }
    panels_ = std::move(next);
    windows_.clear();  // they index the panels before
    no_room_.clear();
    // What no panel shows any more goes; a refused one is remembered, up to a point, to be logged once.
    std::erase_if(pictures_, [&](const auto& p) { return p.second.icon ? p.second.icon.use_count() == 1 : pictures_.size() > kRefusedMax; });
}

void PanelBoard::Place(const Theme& t, const PixelRect& area, float s, const std::vector<PixelRect>& keep_clear) {
    std::vector<StackPanel> stack;
    for (const Panel& p : panels_) {
        const Size size = p.view->Measure(t, s * static_cast<float>(p.item.scale));
        stack.push_back({ParseToastSpot(p.item.spot), p.item.attached, p.item.in_clips, static_cast<int>(size.width),
                         static_cast<int>(size.height)});
    }
    StackResult placed = StackPanels(stack, area, ToastCard::EdgeRadius(t, s), s, keep_clear);
    windows_ = std::move(placed.windows);
    no_room_ = std::move(placed.hidden);
}

void PanelBoard::Draw(Canvas& canvas, const Theme& t, float s, const StackWindow& w) {
    Path shape;
    if (w.attached) {
        std::vector<AttachedBand> bands;
        for (const StackWindow::Item& i : w.items)
            bands.push_back({static_cast<float>(i.rect.top), static_cast<float>(i.rect.bottom), panels_[i.panel].view->Surface(t, true)});
        shape = DrawAttachedShape(canvas, w.spot, ToRect(w.shape), ToastCard::EdgeRadius(t, s), bands);
    }
    for (const StackWindow::Item& i : w.items) {
        const Panel& p = panels_[i.panel];
        p.view->Draw(canvas, t, s * static_cast<float>(p.item.scale), ToRect(i.rect), w.attached ? &shape : nullptr);
    }
}

std::vector<PanelButtonAt> PanelBoard::Buttons(const Theme& t, float s, const StackWindow& w) {
    std::vector<PanelButtonAt> out;
    for (const StackWindow::Item& i : w.items) {
        const Panel&    p    = panels_[i.panel];
        const Rect      card = ToRect(i.rect);
        const PanelCard on{Moved(w.attached ? w.shape : i.rect, w.bounds.left, w.bounds.top),
                           w.attached ? ToastCard::EdgeRadius(t, s) : p.view->Radius(t, s * static_cast<float>(p.item.scale), card),
                           w.attached ? static_cast<int>(w.spot) : -1};
        for (PanelView::Button& b : p.view->Buttons(t, s * static_cast<float>(p.item.scale), card)) {
            const PixelRect at = Moved(Rounded(b.rect), w.bounds.left, w.bounds.top);
            if (!Empty(at)) out.push_back({{p.item.addon, p.item.id, std::move(b.id)}, at, nullptr, on});
        }
    }
    return out;
}

bool PanelBoard::SetPointed(const PanelButtonId& pointed, bool down) {
    bool changed = false;
    for (Panel& p : panels_) {
        const bool here = !pointed.None() && p.item.addon == pointed.addon && p.item.id == pointed.panel;
        if (p.view->SetPointed(here ? pointed.button : std::string(), here && down)) {
            p.revision = ++revisions_;
            changed    = true;
        }
    }
    return changed;
}

std::vector<int64_t> PanelBoard::Look(const StackWindow& w) const {
    std::vector<int64_t> look{w.bounds.right - w.bounds.left, w.bounds.bottom - w.bounds.top};
    const auto           add = [&](const PixelRect& r) { look.insert(look.end(), {r.left, r.top, r.right, r.bottom}); };
    add(w.shape);
    for (const StackWindow::Item& i : w.items) {
        look.push_back(panels_[i.panel].revision);
        add(i.rect);
    }
    return look;
}

}  // namespace ombra_ui
