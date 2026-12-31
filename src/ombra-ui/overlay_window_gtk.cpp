#include "ombra-ui/overlay_window_gtk.h"

#include "ombra-ui/ui/controls.h"
#include "ombra/log.h"

#include <gtk4-layer-shell.h>

#include <cmath>
#include <utility>

namespace ombra_ui {
namespace {

constexpr guint kStatusTimerMs = 1000;
constexpr guint kMeterTimerMs = 33;  // the Audio page's level meters
// What a touchpad scrolls for one notch of a wheel, in GTK's own units.
constexpr double kSurfaceUnitsPerNotch = 40;

// The widget that fills the window: it only shows the frame its owner built last.
struct View {
    GtkWidget      parent;
    OverlayWindow* owner;
};
struct ViewClass {
    GtkWidgetClass parent;
};
G_DEFINE_TYPE(View, view, GTK_TYPE_WIDGET)

std::wstring Wide(const char* utf8) {
    std::wstring out;
    for (const char* p = utf8; *p; p = g_utf8_next_char(p)) out += static_cast<wchar_t>(g_utf8_get_char(p));
    return out;
}

unsigned ModsOf(GdkModifierType m) {
    return ((m & GDK_ALT_MASK) ? kModAlt : 0u) | ((m & GDK_CONTROL_MASK) ? kModCtrl : 0u) | ((m & GDK_SHIFT_MASK) ? kModShift : 0u) |
           ((m & GDK_SUPER_MASK) ? kModWin : 0u);
}

unsigned ModOfKey(guint keyval) {
    switch (keyval) {
        case GDK_KEY_Shift_L: case GDK_KEY_Shift_R:     return kModShift;
        case GDK_KEY_Control_L: case GDK_KEY_Control_R: return kModCtrl;
        case GDK_KEY_Alt_L: case GDK_KEY_Alt_R:
        case GDK_KEY_Meta_L: case GDK_KEY_Meta_R:       return kModAlt;  // Meta: Alt pressed with Shift down
        case GDK_KEY_Super_L: case GDK_KEY_Super_R:     return kModWin;
        default:                                        return 0;
    }
}

// The numbers of ui/keys.h, for the keys that aren't told apart by what they type.
unsigned NamedKey(guint k) {
    switch (k) {
        case GDK_KEY_BackSpace: return kKeyBackspace;
        case GDK_KEY_Tab: case GDK_KEY_ISO_Left_Tab: case GDK_KEY_KP_Tab: return kKeyTab;
        case GDK_KEY_Return: case GDK_KEY_KP_Enter: return kKeyEnter;
        case GDK_KEY_Shift_L: case GDK_KEY_Shift_R: return 0x10;
        case GDK_KEY_Control_L: case GDK_KEY_Control_R: return 0x11;
        case GDK_KEY_Alt_L: case GDK_KEY_Alt_R: case GDK_KEY_Meta_L: case GDK_KEY_Meta_R: case GDK_KEY_ISO_Level3_Shift: return 0x12;
        case GDK_KEY_Pause: return 0x13;
        case GDK_KEY_Caps_Lock: return 0x14;
        case GDK_KEY_Escape: return kKeyEscape;
        case GDK_KEY_space: case GDK_KEY_KP_Space: return kKeySpace;
        case GDK_KEY_Page_Up: case GDK_KEY_KP_Page_Up: return kKeyPageUp;
        case GDK_KEY_Page_Down: case GDK_KEY_KP_Page_Down: return kKeyPageDown;
        case GDK_KEY_End: case GDK_KEY_KP_End: return kKeyEnd;
        case GDK_KEY_Home: case GDK_KEY_KP_Home: return kKeyHome;
        case GDK_KEY_Left: case GDK_KEY_KP_Left: return kKeyLeft;
        case GDK_KEY_Up: case GDK_KEY_KP_Up: return kKeyUp;
        case GDK_KEY_Right: case GDK_KEY_KP_Right: return kKeyRight;
        case GDK_KEY_Down: case GDK_KEY_KP_Down: return kKeyDown;
        case GDK_KEY_Print: return 0x2C;
        case GDK_KEY_Insert: case GDK_KEY_KP_Insert: return 0x2D;
        case GDK_KEY_Delete: case GDK_KEY_KP_Delete: return kKeyDelete;
        case GDK_KEY_Super_L: return 0x5B;
        case GDK_KEY_Super_R: return 0x5C;
        case GDK_KEY_Menu: return kKeyMenu;
        case GDK_KEY_KP_Multiply: return 0x6A;
        case GDK_KEY_KP_Add: return 0x6B;
        case GDK_KEY_KP_Subtract: return 0x6D;
        case GDK_KEY_KP_Decimal: return 0x6E;
        case GDK_KEY_KP_Divide: return 0x6F;
        default: break;
    }
    if (k >= GDK_KEY_KP_0 && k <= GDK_KEY_KP_9) return 0x60 + (k - GDK_KEY_KP_0);
    if (k >= GDK_KEY_F1 && k <= GDK_KEY_F24) return 0x70 + (k - GDK_KEY_F1);
    return 0;
}

unsigned TypedKey(guint k) {
    k = gdk_keyval_to_upper(k);
    if ((k >= 'A' && k <= 'Z') || (k >= '0' && k <= '9')) return k;
    switch (k) {
        case GDK_KEY_plus: case GDK_KEY_equal: return 0xBB;
        case GDK_KEY_comma:  return kKeyComma;
        case GDK_KEY_minus:  return 0xBD;
        case GDK_KEY_period: return kKeyPeriod;
        default:             return 0;
    }
}

// Letters and digits by what the key types without Shift, as Windows does. The digit row is one also where digits
// need Shift (French, Czech). A key with a letter of another script (Russian) goes by the user's other layouts.
// The rest of the punctuation has no number here yet.
unsigned KeyOf(GdkEvent* e, guint keyval, guint keycode) {
    if (const unsigned key = NamedKey(keyval)) return key;
    GdkDisplay* const d = gdk_event_get_display(e);
    const auto        typed = [&](GdkModifierType with) {
        guint k = 0;
        gdk_display_translate_key(d, keycode, with, static_cast<int>(gdk_key_event_get_layout(e)), &k, nullptr, nullptr, nullptr);
        return k;
    };
    const guint plain = typed(GdkModifierType{}), shifted = typed(GDK_SHIFT_MASK);
    if (shifted >= '0' && shifted <= '9') return shifted;
    if (const unsigned key = TypedKey(plain)) return key;
    const gunichar c = gdk_keyval_to_unicode(plain);
    if (!g_unichar_isalnum(c) || g_unichar_get_script(c) == G_UNICODE_SCRIPT_LATIN) return 0;
    GdkKeymapKey* keys = nullptr;
    guint*        vals = nullptr;
    int           n = 0;
    unsigned      key = 0;
    if (gdk_display_map_keycode(d, keycode, &keys, &vals, &n)) {
        for (int i = 0; i < n && !key; ++i)
            if (keys[i].level == 0) key = TypedKey(vals[i]);
        g_free(keys);
        g_free(vals);
    }
    return key;
}

const char* CursorName(CursorKind k) {
    switch (k) {
        case CursorKind::Arrow:    return "default";
        case CursorKind::Hand:     return "pointer";
        case CursorKind::Move:     return "move";
        case CursorKind::IBeam:    return "text";
        case CursorKind::SizeWe:   return "ew-resize";
        case CursorKind::SizeNs:   return "ns-resize";
        case CursorKind::SizeNwse: return "nwse-resize";
        case CursorKind::SizeNesw: return "nesw-resize";
        case CursorKind::Hidden:   return "none";
    }
    return "default";
}

}  // namespace

void WindowPoster::operator()(std::function<void()> fn) const {
    if (!Open()) return;
    struct Job {
        WindowPoster          to;
        std::function<void()> fn;
    };
    // Looked at again on the UI thread: the window may close in between.
    g_idle_add_full(
        G_PRIORITY_DEFAULT,
        [](gpointer p) -> gboolean {
            const auto* const job = static_cast<Job*>(p);
            if (job->to.Open()) job->fn();
            return G_SOURCE_REMOVE;
        },
        new Job{*this, std::move(fn)}, [](gpointer p) { delete static_cast<Job*>(p); });
}

std::function<void(EngineEvent)> OverlayWindow::EventPoster() {
    return [this, post = Poster()](EngineEvent e) { post([this, e] { owner_.OnEngineEvent(e); }); };
}

// Any call to the owner may close the window, so nothing of it is used after one without looking.
struct OverlayWindow::Glue {
    static OverlayWindow& Of(gpointer p) { return *static_cast<OverlayWindow*>(p); }
    static Point At(const OverlayWindow& w, GdkEvent* e) {
        double x = 0, y = 0;
        gdk_event_get_position(e, &x, &y);
        return At(w, x, y);
    }
    static Point At(const OverlayWindow& w, double x, double y) {
        return {static_cast<float>(x) * w.scale_, static_cast<float>(y) * w.scale_};
    }

    static void Snapshot(GtkWidget* self, GtkSnapshot* s) {
        const OverlayWindow* const w = reinterpret_cast<View*>(self)->owner;
        if (!w || !w->node_) return;
        gtk_snapshot_scale(s, 1 / w->scale_, 1 / w->scale_);  // the frame counts physical pixels
        gtk_snapshot_append_node(s, w->node_);
    }
    // After GTK's own handler has given every widget its place, and before the same frame is drawn. Not from the
    // widget's size_allocate: the owner may close the window here.
    static void LaidOut(GdkSurface*, int, int, gpointer p) { Of(p).Measure(); }
    static void ScaleChanged(GObject*, GParamSpec*, gpointer p) { Of(p).Measure(); }
    static void ClassInit(ViewClass* c) { c->parent.snapshot = &Snapshot; }

    // True whatever the owner says: what it leaves would go to GTK's own shortcuts, not to the desktop.
    static gboolean KeyDown(GtkEventControllerKey* c, guint keyval, guint keycode, GdkModifierType state, gpointer p) {
        OverlayWindow&  w = Of(p);
        GdkEvent* const e = gtk_event_controller_get_current_event(GTK_EVENT_CONTROLLER(c));
        const bool      repeat = !w.held_.emplace(keycode, ModOfKey(keyval)).second;  // GDK doesn't say
        KeyEvent        key{KeyOf(e, keyval, keycode), true, repeat, ModsOf(state) | ModOfKey(keyval)};
        key.system = key.vk == kKeyF10 || (key.mods & (kModAlt | kModCtrl)) == kModAlt;
        SetHeldMods(key.mods);
        const WindowPoster here = w.Poster();
        const bool         paste = key.vk == 'V' && key.mods == kModCtrl;
        w.SyncText();
        if (w.text_ && !paste && w.InputMethodTakes(e)) return TRUE;  // it became text, or part of one
        if (!here.Open()) return TRUE;
        w.owner_.OnKey(key);
        if (paste && !repeat && here.Open() && !w.owner_.RecordingShortcut()) w.AskClipboard();
        return TRUE;
    }
    static void KeyUp(GtkEventControllerKey* c, guint keyval, guint keycode, GdkModifierType state, gpointer p) {
        OverlayWindow&  w = Of(p);
        GdkEvent* const e = gtk_event_controller_get_current_event(GTK_EVENT_CONTROLLER(c));
        const WindowPoster here = w.Poster();
        if (w.text_) w.InputMethodTakes(e);
        if (!here.Open()) return;
        w.held_.erase(keycode);  // not there when it was pressed before the window had the keyboard
        // `state` is from before the key; the other Shift may still be down.
        unsigned mods = ModsOf(state) & ~ModOfKey(keyval);
        for (const auto& [code, mod] : w.held_) mods |= mod;
        SetHeldMods(mods);
        const unsigned key = KeyOf(e, keyval, keycode);
        w.owner_.OnKey({key, false, false, mods, key == kKeyF10 || (mods & (kModAlt | kModCtrl)) == kModAlt});
    }
    static void Commit(GtkIMContext*, const char* text, gpointer p) {
        OverlayWindow&     w = Of(p);
        const WindowPoster here = w.Poster();
        for (const wchar_t ch : Wide(text)) {
            w.owner_.OnText(ch);
            if (!here.Open()) return;
        }
    }

    static void PreeditChanged(GtkIMContext* im, gpointer p) {
        OverlayWindow& w = Of(p);
        char*          text = nullptr;
        int            caret = 0;
        gtk_im_context_get_preedit_string(im, &text, nullptr, &caret);
        Composition& c = Composing();
        const std::wstring now = Wide(text ? text : "");
        g_free(text);
        const size_t at = (std::min)(static_cast<size_t>((std::max)(caret, 0)), now.size());
        if (now == c.text && at == c.caret) return;
        c.text = now;
        c.caret = at;
        const WindowPoster here = w.Poster();
        w.owner_.OnPaint();
        if (here.Open()) w.PlaceInputMethod();
    }

    static void Motion(GtkEventControllerMotion*, double x, double y, gpointer p) { Moved(Of(p), At(Of(p), x, y)); }
    static bool Moved(OverlayWindow& w, Point at) {  // false: that closed it
        const WindowPoster here = w.Poster();
        w.pointer_at_ = at;
        w.owner_.OnPointerMove(at);
        if (!here.Open()) return false;
        w.tell_leave_ = w.owner_.WantsPointerLeave();
        return true;
    }
    static void Leave(GtkEventControllerMotion*, gpointer p) {
        OverlayWindow& w = Of(p);
        w.pointer_at_.reset();
        if (std::exchange(w.tell_leave_, false)) w.owner_.OnPointerLeave();
    }
    static gboolean Button(GtkEventControllerLegacy*, GdkEvent* e, gpointer p) {
        OverlayWindow&     w = Of(p);
        const GdkEventType type = gdk_event_get_event_type(e);
        if (type == GDK_GRAB_BROKEN) {
            if (std::exchange(w.pressed_, false)) w.owner_.OnPointerCancel();
            return FALSE;
        }
        if (type == GDK_TOUCH_BEGIN || type == GDK_TOUCH_UPDATE || type == GDK_TOUCH_END || type == GDK_TOUCH_CANCEL) return Touch(w, e, type);
        if (type != GDK_BUTTON_PRESS && type != GDK_BUTTON_RELEASE) return FALSE;
        SetHeldMods(ModsOf(gdk_event_get_modifier_state(e)));
        const guint button = gdk_button_event_get_button(e);
        if (button == GDK_BUTTON_PRIMARY || button == GDK_BUTTON_SECONDARY) Pressed(w, button == GDK_BUTTON_SECONDARY, type == GDK_BUTTON_PRESS, At(w, e));
        return TRUE;
    }
    static void Pressed(OverlayWindow& w, bool secondary, bool down, Point at) {
        if (down && !Moved(w, at)) return;  // the window may have come up under a pointer that never moved
        if (down && !Composing().text.empty()) {  // stays with the field it was for, or is dropped
            const WindowPoster here = w.Poster();
            w.ForInputMethods(&gtk_im_context_reset);
            if (!here.Open()) return;
        }
        bool& held = secondary ? w.secondary_down_ : w.pressed_;
        if (!std::exchange(held, down) && !down) return;
        if (secondary) down ? w.owner_.OnSecondaryDown(at) : w.owner_.OnContextMenu(at);
        else down ? w.owner_.OnPointerDown(at) : w.owner_.OnPointerUp(at);
    }
    // The first finger is the left button; others are left out until it is up.
    static gboolean Touch(OverlayWindow& w, GdkEvent* e, GdkEventType type) {
        GdkEventSequence* const finger = gdk_event_get_event_sequence(e);
        if (type == GDK_TOUCH_BEGIN) {
            if (w.finger_ || w.pressed_) return TRUE;
            w.finger_ = finger;
            if (!Moved(w, At(w, e))) return TRUE;
            w.pressed_ = true;
            w.owner_.OnPointerDown(At(w, e));
            return TRUE;
        }
        if (finger != w.finger_) return TRUE;
        if (type == GDK_TOUCH_UPDATE) {
            if (w.pressed_) Moved(w, At(w, e));
            return TRUE;
        }
        w.finger_ = nullptr;
        if (!std::exchange(w.pressed_, false)) return TRUE;
        if (type == GDK_TOUCH_END) w.owner_.OnPointerUp(At(w, e));
        else w.owner_.OnPointerCancel();
        return TRUE;
    }
    static gboolean Scroll(GtkEventControllerScroll* c, double, double dy, gpointer p) {
        if (gtk_event_controller_scroll_get_unit(c) == GDK_SCROLL_UNIT_SURFACE) dy /= kSurfaceUnitsPerNotch;
        Of(p).owner_.OnWheel(static_cast<float>(-dy));
        return TRUE;
    }

    static void ActiveChanged(GObject*, GParamSpec*, gpointer p) {
        OverlayWindow& w = Of(p);
        if (gtk_window_is_active(w.window_)) w.SyncText();
        else w.KeyboardLeft();
    }
    // Hidden for a folder dialog: the release of what is pressed never comes.
    static void Unmapped(GtkWidget*, gpointer p) { Of(p).KeyboardLeft(); }
    static void ThemeChanged(GObject*, GParamSpec*, gpointer p) { Of(p).owner_.OnSystemThemeChanged(); }
    static gboolean CloseRequest(GtkWindow*, gpointer p) {
        Of(p).owner_.OnClose();
        return TRUE;  // the owner closes it
    }

    static gboolean Status(gpointer p) {
        Of(p).owner_.OnStatusTimer();
        return G_SOURCE_CONTINUE;  // Close removes it, also from inside this
    }
    static gboolean HeadlessTick(gpointer p) {
        Of(p).owner_.OnFrameTick();
        return G_SOURCE_CONTINUE;
    }
    static gboolean Meter(gpointer p) {
        Of(p).owner_.OnMeterTimer();
        return G_SOURCE_CONTINUE;
    }
    static gboolean Tick(GtkWidget*, GdkFrameClock*, gpointer p) {
        Of(p).owner_.OnFrameTick();
        return G_SOURCE_CONTINUE;
    }

    struct Ask {
        OverlayWindow* window;
        WindowPoster   here;
    };
    static void ClipboardRead(GObject* source, GAsyncResult* r, gpointer p) {
        const std::unique_ptr<Ask> ask(static_cast<Ask*>(p));
        char* const text = gdk_clipboard_read_text_finish(GDK_CLIPBOARD(source), r, nullptr);
        if (text && ask->here.Open() && !ask->window->owner_.RecordingShortcut()) ask->window->owner_.OnPaste(Wide(text));
        g_free(text);
    }
};

namespace {
void (*g_view_class_init)(ViewClass*) = nullptr;
void view_class_init(ViewClass* c) { g_view_class_init(c); }
void view_init(View*) {}
}  // namespace

OverlayWindow::~OverlayWindow() {
    Close();
    g_clear_pointer(&node_, gsk_render_node_unref);
}

bool OverlayWindow::Create() {
    if (Open()) return true;
    if (!gdk_display_get_default() || !gtk_layer_is_supported()) {
        ombra::Log::Warn("overlay: %s", gdk_display_get_default() ? "this desktop has no layer-shell, so there is no window" : "no display to open on");
        return false;
    }
    window_ = GTK_WINDOW(gtk_window_new());
    gtk_layer_init_for_window(window_);
    gtk_layer_set_namespace(window_, "ombra");
    gtk_layer_set_layer(window_, GTK_LAYER_SHELL_LAYER_OVERLAY);
    for (const auto edge : {GTK_LAYER_SHELL_EDGE_LEFT, GTK_LAYER_SHELL_EDGE_RIGHT, GTK_LAYER_SHELL_EDGE_TOP, GTK_LAYER_SHELL_EDGE_BOTTOM})
        gtk_layer_set_anchor(window_, edge, TRUE);
    gtk_layer_set_exclusive_zone(window_, -1);  // over the desktop's own panels, moving none of them

    // The theme paints a window's background; ours is the frame alone. Once: it is the display's, not the window's.
    static const bool styled = [] {
        GtkCssProvider* const css = gtk_css_provider_new();
        gtk_css_provider_load_from_string(css, "window.ombra{background:none;}");
        gtk_style_context_add_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(css), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
        g_object_unref(css);
        return true;
    }();
    static_cast<void>(styled);
    gtk_widget_add_css_class(GTK_WIDGET(window_), "ombra");

    g_view_class_init = &Glue::ClassInit;
    view_ = GTK_WIDGET(g_object_new(view_get_type(), nullptr));
    reinterpret_cast<View*>(view_)->owner = this;
    gtk_widget_set_focusable(view_, TRUE);
    gtk_window_set_child(window_, view_);

    im_ = gtk_im_multicontext_new();
    compose_ = gtk_im_context_simple_new();
    for (GtkIMContext* const im : {im_, compose_}) {
        gtk_im_context_set_client_widget(im, view_);
        g_signal_connect(im, "commit", G_CALLBACK(&Glue::Commit), this);
        g_signal_connect(im, "preedit-changed", G_CALLBACK(&Glue::PreeditChanged), this);
    }

    GtkEventController* const key = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(key, GTK_PHASE_CAPTURE);  // before the window's own Tab and Enter
    g_signal_connect(key, "key-pressed", G_CALLBACK(&Glue::KeyDown), this);
    g_signal_connect(key, "key-released", G_CALLBACK(&Glue::KeyUp), this);
    gtk_widget_add_controller(GTK_WIDGET(window_), key);
    GtkEventController* const motion = gtk_event_controller_motion_new();
    g_signal_connect(motion, "enter", G_CALLBACK(&Glue::Motion), this);
    g_signal_connect(motion, "motion", G_CALLBACK(&Glue::Motion), this);
    g_signal_connect(motion, "leave", G_CALLBACK(&Glue::Leave), this);
    gtk_widget_add_controller(view_, motion);
    GtkEventController* const button = gtk_event_controller_legacy_new();
    g_signal_connect(button, "event", G_CALLBACK(&Glue::Button), this);
    gtk_widget_add_controller(view_, button);
    GtkEventController* const scroll = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_VERTICAL);
    g_signal_connect(scroll, "scroll", G_CALLBACK(&Glue::Scroll), this);
    gtk_widget_add_controller(view_, scroll);

    g_signal_connect(window_, "notify::is-active", G_CALLBACK(&Glue::ActiveChanged), this);
    g_signal_connect(window_, "unmap", G_CALLBACK(&Glue::Unmapped), this);
    g_signal_connect(window_, "close-request", G_CALLBACK(&Glue::CloseRequest), this);
    g_signal_connect(gtk_widget_get_settings(view_), "notify::gtk-interface-color-scheme", G_CALLBACK(&Glue::ThemeChanged), this);
    Created();
    return true;
}

bool OverlayWindow::CreateHeadless(int width, int height, float scale) {
    if (window_ || width <= 0 || height <= 0 || !(scale > 0)) return false;
    g_clear_pointer(&node_, gsk_render_node_unref);
    width_ = width;
    height_ = height;
    scale_ = scale;
    if (!std::exchange(headless_, true)) Created();
    return true;
}

void OverlayWindow::Created() {
    status_timer_ = g_timeout_add(kStatusTimerMs, &Glue::Status, this);
}

void OverlayWindow::Show(Keyboard keyboard) {
    if (!window_ || std::exchange(shown_, true)) return;
    gtk_layer_set_keyboard_mode(window_, keyboard == Keyboard::Exclusive ? GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE
                                                                        : GTK_LAYER_SHELL_KEYBOARD_MODE_ON_DEMAND);
    gtk_widget_realize(GTK_WIDGET(window_));
    GdkSurface* const surface = gtk_native_get_surface(GTK_NATIVE(window_));
    g_signal_connect(surface, "layout", G_CALLBACK(&Glue::LaidOut), this);
    g_signal_connect(surface, "notify::scale", G_CALLBACK(&Glue::ScaleChanged), this);
    gtk_window_present(window_);
    gtk_widget_grab_focus(view_);
}

void OverlayWindow::Close() {
    if (!Open()) return;
    ++*life_;
    SetFrameTicks(false);
    SetMeterTicks(false);
    g_source_remove(std::exchange(status_timer_, 0));
    held_.clear();
    SetHeldMods(0);
    shown_ = text_ = pressed_ = secondary_down_ = tell_leave_ = false;
    finger_ = nullptr;
    pointer_at_.reset();
    pointer_ = CursorKind::Arrow;
    if (std::exchange(headless_, false)) return;  // its last frame stays readable

    // Nothing GTK still says while it takes the window down may reach the owner.
    reinterpret_cast<View*>(view_)->owner = nullptr;
    g_signal_handlers_disconnect_by_data(gtk_widget_get_settings(view_), this);
    if (GdkSurface* const surface = gtk_native_get_surface(GTK_NATIVE(window_))) g_signal_handlers_disconnect_by_data(surface, this);
    g_signal_handlers_disconnect_by_data(window_, this);
    for (GtkWidget* const widget : {GTK_WIDGET(window_), view_}) {
        GListModel* const all = gtk_widget_observe_controllers(widget);
        for (guint i = 0; i < g_list_model_get_n_items(all); ++i) {
            gpointer const c = g_list_model_get_item(all, i);
            g_signal_handlers_disconnect_by_data(c, this);
            g_object_unref(c);
        }
        g_object_unref(all);
    }
    for (GtkIMContext** const im : {&im_, &compose_}) {
        g_signal_handlers_disconnect_by_data(*im, this);
        gtk_im_context_set_client_widget(*im, nullptr);
        g_clear_object(im);
    }
    composing_keys_ = false;
    Composing() = {};
    view_ = nullptr;
    gtk_window_destroy(std::exchange(window_, nullptr));
    g_clear_pointer(&node_, gsk_render_node_unref);
    width_ = height_ = 0;
}

void OverlayWindow::Run() {
    const WindowPoster here = Poster();
    while (here.Open()) g_main_context_iteration(nullptr, TRUE);
}

void OverlayWindow::RunFor(int ms) {
    const WindowPoster here = Poster();
    bool               over = false;
    // Last in line: what is due by then comes first.
    const guint timer = g_timeout_add_full(G_PRIORITY_LOW, static_cast<guint>((std::max)(ms, 0)),
                                           [](gpointer p) -> gboolean { return *static_cast<bool*>(p) = true, G_SOURCE_CONTINUE; }, &over, nullptr);
    while (!over && here.Open()) g_main_context_iteration(nullptr, TRUE);
    g_source_remove(timer);
}

void OverlayWindow::SendKey(unsigned vk, bool down, unsigned mods, bool repeat) {
    if (!Open()) return;
    SetHeldMods(mods);
    owner_.OnKey({vk, down, down && repeat, mods, vk == kKeyF10 || (mods & (kModAlt | kModCtrl)) == kModAlt});
}

void OverlayWindow::SendText(wchar_t ch) {
    if (Open() && !owner_.RecordingShortcut()) owner_.OnText(ch);
}

void OverlayWindow::SendMove(Point at) {
    if (Open()) Glue::Moved(*this, at);
}

void OverlayWindow::SendButton(bool secondary, bool down, Point at) {
    if (Open()) Glue::Pressed(*this, secondary, down, at);
}

void OverlayWindow::SendWheel(float notches) {
    if (Open()) owner_.OnWheel(notches);
}

void OverlayWindow::Measure() {
    const float scale = static_cast<float>(gdk_surface_get_scale(gtk_native_get_surface(GTK_NATIVE(window_))));
    const int   w = static_cast<int>(std::lround(gtk_widget_get_width(view_) * scale));
    const int   h = static_cast<int>(std::lround(gtk_widget_get_height(view_) * scale));
    if (w <= 0 || h <= 0 || (w == width_ && h == height_ && scale == scale_)) return;
    width_ = w;
    height_ = h;
    scale_ = scale;
    owner_.OnResized();
}

bool OverlayWindow::Frame(const std::function<bool(Canvas&)>& draw, const std::function<void(Canvas&, size_t)>&) {
    if (!Open() || width_ == 0) return false;
    GskRenderNode* node = nullptr;
    for (bool again = true; again;) {
        g_clear_pointer(&node, gsk_render_node_unref);
        GtkSnapshot* const s = gtk_snapshot_new();
        {
            Canvas canvas = CanvasOn(s);
            again = draw(canvas);
        }
        node = gtk_snapshot_free_to_node(s);  // null when nothing was drawn
    }
    g_clear_pointer(&node_, gsk_render_node_unref);
    node_ = node;
    SyncText();
    if (view_) gtk_widget_queue_draw(view_);
    return true;
}

bool OverlayWindow::ReadFrame(std::vector<uint8_t>& bgra, int& width, int& height, bool second) const {
    if (width_ == 0 || second) return false;
    width = width_;
    height = height_;
    bgra.assign(static_cast<size_t>(width) * static_cast<size_t>(height) * 4, 0);
    if (!node_) return true;  // an empty frame
    GskRenderer* const renderer = gsk_cairo_renderer_new();
    const bool         ok = gsk_renderer_realize(renderer, nullptr, nullptr);
    if (ok) {
        const graphene_rect_t       all = GRAPHENE_RECT_INIT(0, 0, static_cast<float>(width), static_cast<float>(height));
        GdkTexture* const           texture = gsk_renderer_render_texture(renderer, node_, &all);
        GdkTextureDownloader* const d = gdk_texture_downloader_new(texture);
        gdk_texture_downloader_set_format(d, GDK_MEMORY_B8G8R8A8_PREMULTIPLIED);
        gdk_texture_downloader_download_into(d, bgra.data(), static_cast<size_t>(width) * 4);
        gdk_texture_downloader_free(d);
        g_object_unref(texture);
        gsk_renderer_unrealize(renderer);
    }
    g_object_unref(renderer);
    return ok;
}

void OverlayWindow::SetPointer(CursorKind kind) {
    if (!Open() || std::exchange(pointer_, kind) == kind || !view_) return;
    gtk_widget_set_cursor_from_name(view_, CursorName(kind));
}

void OverlayWindow::SetMeterTicks(bool on) {
    if (on == (meter_timer_ != 0) || !Open()) return;
    if (on) meter_timer_ = g_timeout_add(kMeterTimerMs, &Glue::Meter, this);
    else g_source_remove(std::exchange(meter_timer_, 0));
}

void OverlayWindow::SetFrameTicks(bool on) {
    if (on == (frame_tick_ != 0) || !Open()) return;
    if (headless_) {
        if (on) frame_tick_ = g_timeout_add(1000 / 60, &Glue::HeadlessTick, this);
        else g_source_remove(std::exchange(frame_tick_, 0));
        return;
    }
    if (on) frame_tick_ = gtk_widget_add_tick_callback(view_, &Glue::Tick, this, nullptr);
    else gtk_widget_remove_tick_callback(view_, std::exchange(frame_tick_, 0));
}

// The input method is on only while a field takes text: it eats keys, Space among them.
void OverlayWindow::SyncText() {
    if (!im_) return;
    const bool on = gtk_window_is_active(window_) && owner_.WantsText() && !owner_.RecordingShortcut();
    if (std::exchange(text_, on) == on) return;
    if (on) {
        ForInputMethods(&gtk_im_context_focus_in);
    } else {
        ForInputMethods(&gtk_im_context_reset);
        ForInputMethods(&gtk_im_context_focus_out);
    }
}

void OverlayWindow::ForInputMethods(void (*what)(GtkIMContext*)) {
    composing_keys_ = false;
    for (GtkIMContext* const now : {im_, compose_}) {
        if (!im_) return;  // it may still type, and that close the window
        GtkIMContext* const im = GTK_IM_CONTEXT(g_object_ref(now));
        what(im);
        g_object_unref(im);
    }
}

void OverlayWindow::PlaceInputMethod() {
    if (!im_) return;
    const Rect&        at = Composing().at;
    const GdkRectangle caret{static_cast<int>(at.left / scale_), static_cast<int>(at.top / scale_), 1,
                             static_cast<int>(std::ceil((at.bottom - at.top) / scale_))};
    gtk_im_context_set_cursor_location(im_, &caret);
}

bool OverlayWindow::InputMethodTakes(GdkEvent* key) {
    PlaceInputMethod();
    const WindowPoster here = Poster();
    const auto         takes = [key](GtkIMContext* to) {
        GtkIMContext* const im = GTK_IM_CONTEXT(g_object_ref(to));  // what it types may close the window
        const bool          took = gtk_im_context_filter_keypress(im, key);
        g_object_unref(im);
        return took;
    };
    if (!composing_keys_ && takes(im_)) return true;
    if (!here.Open()) return true;
    const guint keyval = gdk_key_event_get_keyval(key);
    const bool  starts = gdk_event_get_event_type(key) == GDK_KEY_PRESS &&
                        ((keyval >= GDK_KEY_dead_grave && keyval <= GDK_KEY_dead_longsolidusoverlay) || keyval == GDK_KEY_Multi_key);
    if (!composing_keys_ && !starts) return false;
    const bool took = takes(compose_);
    if (!here.Open()) return true;
    char* text = nullptr;
    gtk_im_context_get_preedit_string(compose_, &text, nullptr, nullptr);
    composing_keys_ = text && *text;
    g_free(text);
    return took;
}

void OverlayWindow::AskClipboard() {
    gdk_clipboard_read_text_async(gtk_widget_get_clipboard(view_), nullptr, &Glue::ClipboardRead, new Glue::Ask{this, Poster()});
}

// No release will come for what is down.
void OverlayWindow::KeyboardLeft() {
    const WindowPoster here = Poster();
    held_.clear();
    SetHeldMods(0);
    secondary_down_ = false;
    finger_ = nullptr;
    SyncText();
    if (here.Open() && std::exchange(pressed_, false)) owner_.OnPointerCancel();
    if (here.Open()) owner_.OnFocusLost();
}

}  // namespace ombra_ui
