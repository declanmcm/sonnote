#pragma once
// Minimal retained-mode widget tree.
//
//   UI::root
//    ├─ Panel (content area, below the menu bar)
//    │   ├─ Canvas (note window)
//    │   └─ Panel (control border)
//    │       └─ Panel (control window)
//    │           └─ Slider / Button / TextBox ...
//    └─ Panel (menu bar)
//        └─ Menu "File"            <- click to open
//            └─ Button / TextBox   <- dropdown items, drawn on top of everything
//
// Layout coordinates are y-DOWN (origin top-left), in pixels, relative to the
// parent's top-left corner. draw() flips to the renderer's y-up space.

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include <glm/glm.hpp>

namespace ui {

struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
    bool contains(float px, float py) const {
        return px >= x && px <= x + w && py >= y && py <= y + h;
    }
};

struct Color { float r = 0, g = 0, b = 0; };

enum class Kind { Panel, Canvas, Button, Slider, TextBox, Menu };

struct Widget {
    Kind kind = Kind::Panel;

    // --- Layout ---
    Rect  local;              // relative to parent (pixels, or fractions if `relative`)
    bool  relative = false;   // local is a fraction of the parent's size
    float inset    = 0.0f;    // shrink by this many pixels on every side
    // Custom layout: given the parent's screen rect, return this widget's rect.
    // Overrides `local`/`relative`; use it for mixed fixed/fractional sizes.
    std::function<Rect(const Rect& parent)> layoutFn;
    Rect  screen;             // computed by layout(): absolute pixels, y-down

    // --- Appearance ---
    Color color;
    Color textColor;          // label colour for Button / Slider / Menu
    bool  fill = true;        // false = invisible container
    std::string label;
    std::function<std::string()> labelFn;   // dynamic label; overrides `label`
    std::function<Color()>       colorFn;   // dynamic fill colour; overrides `color`
    std::function<bool()>        visibleFn; // empty = always visible

    // --- Slider: reads and writes *target directly, mapped to [lo, hi] ---
    float* target = nullptr;
    float  lo = 0.0f, hi = 1.0f;

    // --- TextBox: edits *text directly ---
    std::string* text = nullptr;
    bool   labelLeft = false;  // label to the left instead of above
    size_t maxLen = 15;

    // --- Behaviour ---
    std::function<void(Widget&)> onClick;   // Button
    std::function<void(Widget&)> onDoubleClick;  // Button: second click of a double-click
    std::function<void(Widget&)> onChange;  // Slider, TextBox
    std::function<void(Widget&)> onCommit;  // TextBox: editing finished (Enter or focus lost)
    std::function<void(Widget&)> onEnter;   // TextBox: Enter pressed, before onCommit

    // --- Tree ---
    Widget* parent = nullptr;
    std::vector<std::unique_ptr<Widget>> children;  // for a Menu: its dropdown items

    // Keeps the label string alive for as long as the renderer might use it.
    std::string drawnLabel;
    std::string drawnText;                 // TextBox: shortened text, kept alive for the renderer
    std::vector<std::string> drawnLines;   // TextBox: its wrapped lines while being edited

    Widget* add(std::unique_ptr<Widget> child) {
        child->parent = this;
        children.push_back(std::move(child));
        return children.back().get();
    }

    bool visible() const { return !visibleFn || visibleFn(); }
    std::string currentLabel() const { return labelFn ? labelFn() : label; }

    float normalized() const {
        if (!target || hi == lo) return 0.0f;
        return std::clamp((*target - lo) / (hi - lo), 0.0f, 1.0f);
    }
    void setNormalized(float t) {
        if (target) *target = lo + std::clamp(t, 0.0f, 1.0f) * (hi - lo);
    }
};

// ---------------------------------------------------------------- factories

inline std::unique_ptr<Widget> panel(Rect r, Color c, float inset = 0.0f,
                                     bool relative = false, Kind kind = Kind::Panel) {
    auto w = std::make_unique<Widget>();
    w->kind = kind; w->local = r; w->color = c;
    w->inset = inset; w->relative = relative;
    return w;
}

// A panel positioned by a function of its parent's rect.
inline std::unique_ptr<Widget> panelFn(std::function<Rect(const Rect&)> fn, Color c,
                                       bool fill = true) {
    auto w = std::make_unique<Widget>();
    w->layoutFn = std::move(fn); w->color = c; w->fill = fill;
    return w;
}

inline std::unique_ptr<Widget> button(Rect r, std::string label,
                                      std::function<void(Widget&)> onClick,
                                      Color c = {0.8f, 0.7f, 0.3f}) {
    auto w = std::make_unique<Widget>();
    w->kind = Kind::Button; w->local = r; w->color = c;
    w->label = std::move(label); w->onClick = std::move(onClick);
    return w;
}

// Label is generated as "<name>: <value * displayScale>".
inline std::unique_ptr<Widget> slider(Rect r, std::string name, float* target,
                                      float lo, float hi, float displayScale = 1.0f,
                                      std::function<void(Widget&)> onChange = {},
                                      Color c = {0.8f, 0.7f, 0.3f}) {
    auto w = std::make_unique<Widget>();
    w->kind = Kind::Slider; w->local = r; w->color = c;
    w->target = target; w->lo = lo; w->hi = hi;
    w->onChange = std::move(onChange);
    w->labelFn = [name = std::move(name), target, displayScale] {
        char buf[64];
        std::snprintf(buf, sizeof buf, "%s: %.3f", name.c_str(), *target * displayScale);
        return std::string(buf);
    };
    return w;
}

inline std::unique_ptr<Widget> textBox(Rect r, std::string label, std::string* text,
                                       std::function<void(Widget&)> onChange = {},
                                       bool labelLeft = false,
                                       Color c = {0.2f, 0.2f, 0.2f}) {
    auto w = std::make_unique<Widget>();
    w->kind = Kind::TextBox; w->local = r; w->color = c;
    w->label = std::move(label); w->text = text;
    w->onChange = std::move(onChange); w->labelLeft = labelLeft;
    return w;
}

// Menu-bar header ("File"). Add dropdown items as its children, positioned
// relative to the header's top-left (so the first item usually sits at y = h).
inline std::unique_ptr<Widget> menu(Rect r, std::string label) {
    auto w = std::make_unique<Widget>();
    w->kind = Kind::Menu; w->local = r;
    w->color = {0.10f, 0.10f, 0.10f}; w->textColor = {1, 1, 1};
    w->label = std::move(label);
    return w;
}

inline std::unique_ptr<Widget> menuItem(Rect r, std::string label,
                                        std::function<void(Widget&)> onClick) {
    auto w = button(r, std::move(label), std::move(onClick), {0.20f, 0.20f, 0.22f});
    w->textColor = {1, 1, 1};
    return w;
}

// ---------------------------------------------------------------- UI

class UI {
public:
    Widget  root;
    Widget* focused  = nullptr;  // text box currently being typed into
    Widget* openMenu = nullptr;  // menu whose dropdown is showing
    Widget* dragging = nullptr;  // slider held down by the mouse

    // Text width in pixels at the text boxes' size (15), for the caret and
    // wrapping. Without it, boxes keep to one line and the caret stays at the end.
    std::function<float(const char*, size_t)> measure;

    // Moving the caret in the focused box
    enum class Nav { Left, Right, WordLeft, WordRight, Home, End, Up, Down };
    static constexpr float LINE_H = 17.0f;   // between wrapped lines

    void layout(float width, float height) {
        root.screen = {0, 0, width, height};
        for (auto& c : root.children) layoutNode(*c, root.screen);
    }

    // Ends text editing, firing the box's onCommit.
    void blur() {
        Widget* w = focused;
        focused = nullptr;
        caretFor = nullptr;
        if (w && w->onCommit) w->onCommit(*w);
    }

    void closeMenu() {
        if (focused && focused->parent == openMenu) blur();
        openMenu = nullptr;
    }

    // x, y in window pixels, y-down. Returns true if the UI used the click,
    // so the caller shouldn't also pass it to the canvas.
    // `clicks` is 2 for the second click of a double-click.
    bool mouseDown(float x, float y, int clicks = 1) {
        if (openMenu) {
            // While a dropdown is open, it gets first pick of every click.
            for (auto it = openMenu->children.rbegin(); it != openMenu->children.rend(); ++it) {
                if ((*it)->visible() && (*it)->screen.contains(x, y)) {
                    blur();
                    return activate(**it, x, y, clicks);
                }
            }
            // Clicked anywhere else: just close the menu and swallow the click.
            closeMenu();
            return true;
        }

        // A click inside the box being edited (grown to fit its lines) moves the caret
        if (focused && focused->text && editRect().contains(x, y)) {
            syncCaret();
            caret = caretAt(*focused, x, y);
            return true;
        }
        blur();
        Widget* w = hitTest(root, x, y);
        return w ? activate(*w, x, y, clicks) : false;
    }

    // A held slider follows the mouse, even outside its own rect.
    void mouseMove(float x) { if (dragging) setSlider(*dragging, x); }
    void mouseUp() { dragging = nullptr; }

    // Returns true if the key went into a focused text box.
    bool keyDown(int key) {
        if (!focused || !focused->text) return false;
        if (key == '\r' || key == '\n') {           // Enter: finish editing
            if (focused->onEnter) focused->onEnter(*focused);
            if (focused->parent == openMenu) closeMenu();
            blur();
            return true;
        }
        // Printable characters arrive through textInput(), which knows about
        // Shift and the keyboard layout; here they are only swallowed.
        // Backspace deletes before the caret, Delete after it.
        std::string& t = *focused->text;
        syncCaret();
        bool changed = false;
        if (key == 8 && caret > 0) { t.erase(--caret, 1); changed = true; }
        else if (key == 127 && caret < t.size()) { t.erase(caret, 1); changed = true; }
        if (changed && focused->onChange) focused->onChange(*focused);
        return true;
    }

    // Arrow keys, Home and End in the focused box. Returns true if it took them.
    bool navigate(Nav n) {
        if (!focused || !focused->text) return false;
        syncCaret();
        const std::string& t = *focused->text;
        auto isWord = [&t](size_t i) { return std::isalnum((unsigned char)t[i]) || t[i] == '_' || t[i] == '.'; };
        switch (n) {
            case Nav::Left:  if (caret > 0) caret--; break;
            case Nav::Right: if (caret < t.size()) caret++; break;
            case Nav::WordLeft:    // to the start of this word, or the one before
                while (caret > 0 && !isWord(caret - 1)) caret--;
                while (caret > 0 && isWord(caret - 1)) caret--;
                break;
            case Nav::WordRight:   // past the end of this word, or the next
                while (caret < t.size() && !isWord(caret)) caret++;
                while (caret < t.size() && isWord(caret)) caret++;
                break;
            case Nav::Home: case Nav::End: case Nav::Up: case Nav::Down: {
                // By wrapped line
                std::vector<Span> lines = wrap(*focused);
                const int l = lineOf(lines, caret);
                if (n == Nav::Home) { caret = lines[l].from; break; }
                if (n == Nav::End)  { caret = lines[l].to; break; }
                const int to = l + (n == Nav::Up ? -1 : 1);
                if (to < 0 || to >= (int)lines.size()) break;
                const float x = width(t, lines[l].from, caret);
                caret = nearestIn(t, lines[to], x);
                break;
            }
        }
        return true;
    }

    // Typed text (SDL_TEXTINPUT) for the focused box. Returns true if it took it.
    bool textInput(const char* utf8) {
        if (!focused || !focused->text) return false;
        std::string& t = *focused->text;
        syncCaret();
        bool changed = false;
        for (const char* c = utf8; *c; c++)   // printable ASCII only: the font has no other glyphs
            if (*c >= 32 && *c <= 126 && t.size() < focused->maxLen) { t.insert(caret++, 1, *c); changed = true; }
        if (changed && focused->onChange) focused->onChange(*focused);
        return true;
    }

    // Draws the tree, except open dropdowns.
    template <class Renderer>
    void draw(Renderer& r, float screenHeight) {
        // A box being edited grows down to show all its lines; whatever it covers isn't drawn
        cover = focused && focused->text && focused->visible() ? editRect() : Rect{0, 0, 0, 0};
        if (focused && cover.h <= focused->screen.h) cover = {0, 0, 0, 0};
        for (auto& c : root.children) drawNode(r, *c, screenHeight);
    }

    // Draws the open dropdown. Call this LAST, after anything else that draws
    // (e.g. the canvas), so the dropdown sits on top.
    template <class Renderer>
    void drawOverlay(Renderer& r, float H) {
        if (!openMenu) return;

        // Backdrop around all visible items
        bool any = false;
        float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        for (auto& c : openMenu->children) {
            if (!c->visible()) continue;
            const Rect& s = c->screen;
            if (!any) { x0 = s.x; y0 = s.y; x1 = s.x + s.w; y1 = s.y + s.h; any = true; }
            x0 = std::min(x0, s.x);       y0 = std::min(y0, s.y);
            x1 = std::max(x1, s.x + s.w); y1 = std::max(y1, s.y + s.h);
        }
        if (!any) return;
        const float pad = 3.0f;
        y0 = std::min(y0, openMenu->screen.y + openMenu->screen.h);  // join up with header
        r.addRect(x0 - pad, H - (y1 + pad), (x1 - x0) + 2 * pad, (y1 - y0) + pad,
                  0.12f, 0.12f, 0.13f);

        for (auto& c : openMenu->children) drawNode(r, *c, H);
    }

private:
    size_t caret = 0;            // in the focused box's text
    Widget* caretFor = nullptr;  // the box `caret` belongs to (focus can be set from outside)
    Rect cover{0, 0, 0, 0};      // the grown edit box, while drawing

    struct Span { size_t from, to; };   // a wrapped line: text[from, to)

    void syncCaret() {
        if (caretFor != focused) { caretFor = focused; caret = focused && focused->text ? focused->text->size() : 0; }
        if (focused && focused->text) caret = std::min(caret, focused->text->size());
    }

    float width(const std::string& t, size_t from, size_t to) const {
        return measure ? measure(t.data() + from, to - from) : 0.0f;
    }

    // The box's text in lines that fit its width, broken after a space,
    // comma or operator where possible. Always at least one line.
    std::vector<Span> wrap(const Widget& w) const {
        const std::string& t = *w.text;
        std::vector<Span> lines;
        const float avail = w.screen.w - 6;
        size_t from = 0;
        while (measure && avail > 20 && t.size() - from > 0 && width(t, from, t.size()) > avail) {
            size_t end = from + 1;   // at least one character a line
            while (end < t.size() && width(t, from, end + 1) <= avail) end++;
            size_t cut = end;
            for (size_t k = end; k > from + 1; k--)
                if (std::strchr(" ,+-*/^)", t[k - 1])) { cut = k; break; }
            lines.push_back({from, cut});
            from = cut;
        }
        lines.push_back({from, t.size()});
        return lines;
    }

    static int lineOf(const std::vector<Span>& lines, size_t pos) {
        for (int l = 0; l + 1 < (int)lines.size(); l++)
            if (pos < lines[l].to) return l;
        return (int)lines.size() - 1;
    }

    // The character boundary in a line closest to x pixels from its start
    size_t nearestIn(const std::string& t, Span line, float x) const {
        size_t best = line.from;
        float bestD = 1e9f;
        for (size_t k = line.from; k <= line.to; k++) {
            const float d = std::fabs(width(t, line.from, k) - x);
            if (d < bestD) { bestD = d; best = k; }
        }
        // The end of a wrapped line is the start of the next: stay on this one
        if (best == line.to && line.to < t.size() && best > line.from) best--;
        return best;
    }

    // The focused box, grown down to fit its wrapped lines
    Rect editRect() const {
        Rect r = focused->screen;
        r.h += (wrap(*focused).size() - 1) * LINE_H;
        return r;
    }

    size_t caretAt(const Widget& w, float x, float y) const {
        std::vector<Span> lines = wrap(w);
        const int l = std::clamp((int)std::floor((y - w.screen.y - 1) / LINE_H), 0, (int)lines.size() - 1);
        return nearestIn(*w.text, lines[l], x - (w.screen.x + 2));
    }

    static bool overlaps(const Rect& a, const Rect& b) {
        return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h;
    }

    static void setSlider(Widget& w, float x) {
        w.setNormalized((x - w.screen.x) / w.screen.w);
        if (w.onChange) w.onChange(w);
    }

    bool activate(Widget& w, float x, float y, int clicks) {
        switch (w.kind) {
            case Kind::Menu:
                openMenu = &w;
                return true;
            case Kind::Button:
                if (openMenu) closeMenu();          // picking an item closes the menu
                if (clicks >= 2 && w.onDoubleClick) w.onDoubleClick(w);
                else if (w.onClick) w.onClick(w);
                return true;
            case Kind::Slider:
                dragging = &w;
                setSlider(w, x);
                return true;
            case Kind::TextBox:
                focused = &w;                       // menu stays open while typing
                caretFor = &w;
                caret = w.text ? (measure ? caretAt(w, x, y) : w.text->size()) : 0;
                return true;
            default:
                return false;   // panels and the canvas don't consume clicks
        }
    }

    static void layoutNode(Widget& w, const Rect& p) {
        Rect s;
        if (w.layoutFn)      s = w.layoutFn(p);
        else if (w.relative) s = {p.x + w.local.x * p.w, p.y + w.local.y * p.h,
                                  w.local.w * p.w, w.local.h * p.h};
        else                 s = {p.x + w.local.x, p.y + w.local.y, w.local.w, w.local.h};
        s.x += w.inset; s.y += w.inset;
        s.w -= 2 * w.inset; s.h -= 2 * w.inset;
        w.screen = s;
        for (auto& c : w.children) layoutNode(*c, w.screen);
    }

    // Topmost first: children in reverse order, before the widget itself.
    // Children are tested even if they hang outside their parent (no clipping).
    // A menu's dropdown items are only reachable while it's open (see mouseDown).
    static Widget* hitTest(Widget& w, float x, float y) {
        if (!w.visible()) return nullptr;
        if (w.kind != Kind::Menu)
            for (auto it = w.children.rbegin(); it != w.children.rend(); ++it)
                if (Widget* hit = hitTest(**it, x, y)) return hit;
        return w.screen.contains(x, y) ? &w : nullptr;
    }

    template <class Renderer>
    void drawNode(Renderer& r, Widget& w, float H) {
        
        if (!w.visible()) return;
        const Rect& s0 = w.screen;
        // Under the grown edit box: hidden (its text would show through)
        // (a text box's label sits above it, so that counts too)
        if (cover.h > 0 && &w != focused && w.children.empty()) {
            Rect area = s0;
            if (w.kind == Kind::TextBox && !w.labelLeft) { area.y -= 18; area.h += 18; }
            if (overlaps(area, cover)) return;
        }
        const Rect s = &w == focused && cover.h > 0 ? cover : s0;
        const float y = H - (s.y + s.h);              // renderer is y-up
        const glm::vec4 white(1.0f);
        const glm::vec4 text(w.textColor.r, w.textColor.g, w.textColor.b, 1.0f);

        Color c = w.colorFn ? w.colorFn() : w.color;
        if (&w == focused)  c = {0.4f, 0.4f, 0.8f};
        if (&w == openMenu) c = {0.25f, 0.25f, 0.30f};
        if (w.fill) r.addRect(s.x, y, s.w, s.h, c.r, c.g, c.b);

        switch (w.kind) {
            case Kind::Slider:
                r.addRect(s.x + s.w * w.normalized() - 1, y, 2, s.h, 0.8f, 0.0f, 0.0f);
                [[fallthrough]];
            case Kind::Button:
            case Kind::Menu:
                w.drawnLabel = w.currentLabel();
                r.addText(w.drawnLabel.data(), s.x + 2, y + 2, 15.0f, text);
                break;
            case Kind::TextBox:
                w.drawnLabel = w.currentLabel();
                {   // the label stays where it is when the box grows
                    const float y0 = H - (s0.y + s0.h);
                    if (w.labelLeft) r.addText(w.drawnLabel.data(), s.x - 50, y0 + 2, 15.0f, white);
                    else             r.addText(w.drawnLabel.data(), s.x + 2, y0 + 19, 15.0f, white);
                }
                if (!w.text) break;
                if (&w == focused) {
                    // Every line, and the caret
                    syncCaret();
                    const std::string& t = *w.text;
                    std::vector<Span> lines = wrap(w);
                    w.drawnLines.resize(lines.size());
                    const float top = H - (s0.y + s0.h) + 2;   // the first line, as unfocused
                    for (size_t l = 0; l < lines.size(); l++) {
                        w.drawnLines[l] = t.substr(lines[l].from, lines[l].to - lines[l].from);
                        r.addText(w.drawnLines[l].data(), s.x + 2, top - l * LINE_H, 15.0f, text);
                    }
                    const int l = lineOf(lines, caret);
                    const float cx = s.x + 2 + width(t, lines[l].from, caret);
                    r.addRect(cx, top - l * LINE_H - 2, 1, 16, 1.0f, 1.0f, 1.0f);
                } else if (measure && width(*w.text, 0, w.text->size()) > s.w - 4) {
                    // Too long to show: as much as fits, then "..."
                    const std::string& t = *w.text;
                    const float avail = s.w - 4 - width(std::string("..."), 0, 3);
                    size_t n = 0;
                    while (n < t.size() && width(t, 0, n + 1) <= avail) n++;
                    w.drawnText = t.substr(0, n) + "...";
                    r.addText(w.drawnText.data(), s.x + 2, y + 2, 15.0f, text);
                } else {
                    r.addText(w.text->data(), s.x + 2, y + 2, 15.0f, text);
                }
                break;
            default:
                break;
        }

        if (w.kind == Kind::Menu) return;   // dropdown items are drawn by drawOverlay()
        for (auto& ch : w.children) drawNode(r, *ch, H);
    }
};

} // namespace ui
