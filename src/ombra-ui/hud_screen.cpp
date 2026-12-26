#include "ombra-ui/hud_screen.h"

#include "ombra-ui/ui/paint.h"
#include "ombra/hud_layout.h"
#include "ombra/i18n.h"
#include "ombra/log.h"
#include "ombra/panel_layout.h"
#include "ombra/util.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace ombra_ui {

using ombra::JsonValue;
using ombra::Tr;
using ombra::TrC;
using ombra::TrF;
using paint::Paint;

namespace {

struct Spot {
    const char*    key;  // as ui.toast_position
    ToastSpot      spot;
    const wchar_t* name;
};
// By column, then row: kSpots[column * 2 + bottom].
constexpr Spot kSpots[] = {
    {"top_left", ToastSpot::TopLeft, N_(L"Top left")},         {"bottom_left", ToastSpot::BottomLeft, N_(L"Bottom left")},
    {"top_center", ToastSpot::TopCenter, N_(L"Top middle")},   {"bottom_center", ToastSpot::BottomCenter, N_(L"Bottom middle")},
    {"top_right", ToastSpot::TopRight, N_(L"Top right")},      {"bottom_right", ToastSpot::BottomRight, N_(L"Bottom right")},
};
int IndexOf(ToastSpot spot) {
    for (int i = 0; i < static_cast<int>(std::size(kSpots)); ++i)
        if (kSpots[i].spot == spot) return i;
    return 0;
}

// DIPs. The card's rows; FitCard adds up the same ones DrawCard draws.
constexpr float kCardW = 440, kCardPad = 20, kCardTop = 16, kHead = 56, kGameRow = 42, kFoot = 60;
constexpr float kNameRow = 26, kRow = 35, kNote = 20, kListHead = 22, kListRow = 40, kGap = 12, kAfter = 6;
constexpr float kInner = kCardW - 2 * kCardPad;
constexpr int   kOptionRows = 6, kListMax = 6;
constexpr float kSpotW = 200, kSpotH = 64, kDragStart = 4;

float Width(const D2D1_RECT_F& r) { return r.right - r.left; }
float Height(const D2D1_RECT_F& r) { return r.bottom - r.top; }
bool  Overlap(const D2D1_RECT_F& a, const D2D1_RECT_F& b) {
    return a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom;
}

std::string Str(const JsonValue& o, const char* key) {
    const JsonValue* v = o.Find(key);
    return v && v->type == JsonValue::Type::String ? v->str : std::string();
}

// A panel that has nothing to show yet: its add-on's name in a plain box.
JsonValue NameBox(const std::string& id, const std::string& name) {
    JsonValue text = JsonValue::MakeObject();
    text.Set("text", JsonValue::MakeStr(name));
    JsonValue children = JsonValue::MakeArray();
    children.arr.push_back(std::move(text));
    JsonValue layout = JsonValue::MakeObject();
    layout.Set("column", std::move(children));
    JsonValue panel = JsonValue::MakeObject();
    panel.Set("panel", JsonValue::MakeStr(id));
    panel.Set("layout", std::move(layout));
    return panel;
}

}  // namespace

bool HudScreen::Open(const JsonValue& reply, const JsonValue& config_reply) {
    const JsonValue* list   = reply.Find("panels");
    const JsonValue* config = config_reply.Find("config");
    if (!list || list->type != JsonValue::Type::Array || !config || config->type != JsonValue::Type::Object) {
        ombra::Log::Warn("hud: the engine's answer has no %s", !list || list->type != JsonValue::Type::Array ? "panels" : "config");
        return false;
    }
    // The reply leaves it out until one was saved.
    const JsonValue  none   = JsonValue::MakeArray();
    const JsonValue* layout = config->Find("ui.hud_layout");
    if (!layout) layout = &none;
    // One this version can't read would be overwritten by Save.
    std::string error;
    if (!ombra::ValidateHudLayout(*layout, error)) {
        ombra::Log::Warn("hud: the saved layout can't be edited: %s", error.c_str());
        return false;
    }

    Close();
    panels_.clear();
    std::vector<HudEdit::Name> names;
    for (const JsonValue& p : list->arr) {
        Panel panel;
        panel.addon = Str(p, "addon");
        panel.id    = Str(p, "id");
        panel.name  = ombra::WideFromUtf8(Str(p, "name"));
        panel.title = ombra::WideFromUtf8(Str(p, "title"));
        panel.dir   = ombra::WideFromUtf8(Str(p, "folder"));
        const JsonValue* holds = p.Find("panel");
        auto parsed = holds ? ombra::ParsePanelLayout(*holds, error) : std::nullopt;
        if (parsed) {
            panel.panel = *holds;
        } else {
            panel.panel = NameBox(panel.id, Str(p, "name"));
            parsed      = ombra::ParsePanelLayout(panel.panel, error);
        }
        if (!parsed) {
            ombra::Log::Warn("hud: %s/%s can't be arranged: %s", panel.addon.c_str(), panel.id.c_str(), error.c_str());
            continue;
        }
        const double card = parsed->background ? (parsed->background->rgba & 0xFF) / 255.0 : 1.0;
        panel.own_background = std::round(100 * parsed->opacity * card);
        panel.own_opacity    = std::round(100 * (std::max)(ombra::kHudContentOpacityMin, parsed->root.opacity));
        names.emplace_back(panel.addon, panel.id);
        panels_.push_back(std::move(panel));
    }
    const JsonValue* game = reply.Find("game");
    game_      = game ? Str(*game, "exe") : std::string();
    game_name_ = game ? ombra::WideFromUtf8(Str(*game, "name")) : std::wstring();
    if (game_name_.empty()) game_name_ = ombra::WideFromUtf8(game_);
    target_ = Str(*config, "capture.target");
    // The corner the notifications don't use, as the engine places them.
    default_spot_ = Str(*config, "ui.toast_position") == "top_left" ? ToastSpot::TopRight : ToastSpot::TopLeft;
    edit_         = HudEdit(ombra::ParseHudLayout(*layout), game_, std::move(names));
    return true;
}

void HudScreen::Close() {
    ++opened_;
    saving_ = leaving_ = false;
    problem_.clear();
    drag_.reset();
    to_room_.reset();
    selected_.reset();
    focused_.reset();
    shown_.clear();
    no_room_.clear();
    live_.clear();
    controls_.clear();
    card_ = {};
}

ToastSpot HudScreen::SpotOf(const ombra::HudPanel& how) const {
    return how.spot.empty() ? default_spot_ : ParseToastSpot(how.spot);
}

std::vector<HudScreen::Shown> HudScreen::Arrange(const HudEdit& edit, std::optional<size_t> ghost, std::optional<size_t> without) {
    ombra::PanelFeed    feed;
    std::vector<size_t> order;
    for (const ombra::HudPlace& place : edit.Places()) {
        if (place.how.hidden || place.panel == without) continue;
        const Panel& p = panels_[place.panel];
        const bool   invisible = place.panel == ghost;
        feed.panels.push_back({p.addon, p.id, p.dir, kSpots[IndexOf(SpotOf(place.how))].key, place.how.attached, place.how.in_clips,
                               p.panel, ombra::HudScale(place.how.size), invisible ? 0.0 : place.how.opacity,
                               invisible ? 0.0 : place.how.content_opacity});
        order.push_back(place.panel);
    }
    board_.Set(feed);
    const RECT area{std::lround(area_.left), std::lround(area_.top), std::lround(area_.right), std::lround(area_.bottom)};
    board_.Place(*theme_, area, s_);
    no_room_.clear();
    for (size_t i : board_.NoRoom()) no_room_.push_back(order[i]);
    std::vector<Shown> out;
    for (const StackWindow& w : board_.Windows())
        for (const StackWindow::Item& i : w.items)
            out.push_back({order[i.panel],
                           D2D1::RectF(static_cast<float>(w.bounds.left + i.rect.left), static_cast<float>(w.bounds.top + i.rect.top),
                                       static_cast<float>(w.bounds.left + i.rect.right), static_cast<float>(w.bounds.top + i.rect.bottom)),
                           w.spot, w.attached});
    return out;
}

// Where the dragged panel would land: the spot of the display's sixth the pointer is in, before the
// first panel there whose middle is further from the edge.
void HudScreen::Aim() {
    Drag& d = *drag_;
    if (!d.others) d.others = Arrange(edit_, std::nullopt, d.panel);
    const float fx = (mouse_.x - area_.left) / (std::max)(1.0f, Width(area_));
    const bool  bottom = mouse_.y > (area_.top + area_.bottom) * 0.5f;
    const Spot& spot = kSpots[(fx < 1.0f / 3 ? 0 : fx < 2.0f / 3 ? 1 : 2) * 2 + (bottom ? 1 : 0)];
    d.spot = spot.key;
    d.before.reset();
    for (const Shown& o : *d.others) {  // nearest the edge first
        const float middle = (o.rect.top + o.rect.bottom) * 0.5f;
        if (o.spot != spot.spot || (bottom ? mouse_.y <= middle : mouse_.y >= middle)) continue;
        d.before = o.panel;
        break;
    }
}

std::optional<std::string> HudScreen::SpotWithRoom(size_t panel) {
    for (const Spot& spot : kSpots) {
        HudEdit edit = edit_;
        edit.Move(panel, spot.key, std::nullopt);
        const size_t before = no_room_.size();
        const auto   saved  = no_room_;
        Arrange(edit, std::nullopt, std::nullopt);
        const bool fits = std::find(no_room_.begin(), no_room_.end(), panel) == no_room_.end() && no_room_.size() < before;
        no_room_ = saved;
        if (fits) return spot.key;
    }
    return std::nullopt;
}

template <class T> T& HudScreen::Get(const std::string& name) {
    auto& slot = controls_[name];
    if (!slot) slot = std::make_shared<T>();
    return *static_cast<T*>(slot.get());
}

D2D1_RECT_F HudScreen::R(float x, float y, float w, float h) const {
    return D2D1::RectF(card_.left + x * cs_, card_.top + y * cs_, card_.left + (x + w) * cs_, card_.top + (y + h) * cs_);
}

float HudScreen::PutLeft(Control& c, float x, float cy) {
    const LayoutContext ctx{cs_, theme_};
    const D2D1_SIZE_F   m  = c.Measure(LayoutConstraints{}, ctx);
    const float         px = std::round(card_.left + x * cs_), py = std::round(card_.top + cy * cs_ - m.height * 0.5f);
    c.Arrange(D2D1::RectF(px, py, px + m.width, py + m.height), ctx);
    c.Draw(dc_, *theme_, cs_);
    live_.push_back(&c);
    return m.width / cs_;
}

float HudScreen::PutRight(Control& c, float right, float cy) {
    return PutLeft(c, right - c.Measure(LayoutConstraints{}, LayoutContext{cs_, theme_}).width / cs_, cy);
}

void HudScreen::Text(const std::wstring& text, TypeRole role, float x, float y, float w, float h, const D2D1_COLOR_F& colour) {
    Paint{dc_, *theme_, cs_}.Text(text, role, R(x, y, w, h), colour);
}

void HudScreen::Divider(float y) {
    const D2D1_RECT_F r = R(kCardPad, y, kInner, 0);
    Paint{dc_, *theme_, cs_}.Line(r.left, r.top, r.right, r.top, theme_->color.line, 1.0f);
}

ButtonControl& HudScreen::Button(const std::string& name, const std::wstring& label, ButtonControl::Kind kind, std::function<void()> fn) {
    auto& c    = Get<ButtonControl>(name);
    c.label    = label;
    c.kind     = kind;
    c.on_click = std::move(fn);
    return c;
}

// Outlines stand on the dimmed game in both themes, where a near-black accent would vanish.
D2D1_COLOR_F HudScreen::Mark() const {
    const D2D1_COLOR_F& a = theme_->color.accent;
    return 0.2126f * a.r + 0.7152f * a.g + 0.0722f * a.b < 0.1f ? theme_->color.on_scrim : a;
}

// An empty spot, or where the dragged panel would land.
void HudScreen::DrawSpot(const D2D1_RECT_F& r, const std::wstring& name, bool target) {
    const Paint p{dc_, *theme_, s_};
    const float radius = theme_->size.radius_card() * s_;
    const D2D1_COLOR_F c = target ? Mark() : theme_->color.on_scrim;
    p.Fill(r, radius, D2D1::ColorF(c.r, c.g, c.b, target ? 0.22f : 0.06f));
    if (target) {
        p.Stroke(r, radius, c, 2.0f);
    } else {
        Microsoft::WRL::ComPtr<ID2D1Factory> factory;
        dc_->GetFactory(&factory);
        Microsoft::WRL::ComPtr<ID2D1StrokeStyle> dash;
        const float dashes[] = {4.0f, 3.0f};
        factory->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
                                                               D2D1_LINE_JOIN_ROUND, 10.0f, D2D1_DASH_STYLE_CUSTOM),
                                   dashes, 2, &dash);
        dc_->DrawRoundedRectangle(D2D1::RoundedRect(r, radius, radius), p.B(D2D1::ColorF(c.r, c.g, c.b, 0.55f)).Get(), 1.25f * s_,
                                  dash.Get());
    }
    // On its own dark chip: the game shows through the spot.
    const float cx = (r.left + r.right) * 0.5f, cy = (r.top + r.bottom) * 0.5f;
    const float half = p.TextW(name, TypeRole::Caption) * 0.5f + 8 * s_, h = 11 * s_;
    const D2D1_RECT_F chip = D2D1::RectF(cx - half, cy - h, cx + half, cy + h);
    p.Fill(chip, h, D2D1::ColorF(0, 0, 0, 0.72f));
    p.Text(name, TypeRole::Caption, chip, theme_->color.on_scrim, {TextAlign::Center});
}

void HudScreen::Draw(ID2D1DeviceContext* dc, Theme& theme, const D2D1_RECT_F& area, float s) {
    dc_    = dc;
    theme_ = &theme;
    area_  = area;
    s_     = s;
    live_.clear();
    const D2D1_RECT_F last_card = std::exchange(card_, {});

    const bool moving = Dragging();
    std::optional<HudEdit> preview;
    if (moving) {
        Aim();
        preview = edit_;
        preview->Move(drag_->panel, drag_->spot, drag_->before);
    }
    shown_ = Arrange(preview ? *preview : edit_, moving ? std::optional(drag_->panel) : std::nullopt, std::nullopt);
    if (to_room_ && !moving) {
        if (const auto spot = SpotWithRoom(*to_room_)) {
            edit_.Move(*to_room_, *spot, std::nullopt);
            Select(to_room_);
        } else {
            problem_ = Tr(L"No spot has room for it. Hide another panel first.");
        }
        to_room_.reset();
        shown_ = Arrange(edit_, std::nullopt, std::nullopt);
    }
    // Discard, Reset or the other layout may have hidden it.
    if (selected_ && edit_.Get(*selected_).hidden) selected_.reset();
    if (focused_ && edit_.Get(*focused_).hidden) focused_.reset();

    D2D1::Matrix3x2F base;
    dc->GetTransform(&base);
    const auto draw = [&](PanelBoard& board, const StackWindow& w, float x, float y) {
        dc->SetTransform(D2D1::Matrix3x2F::Translation(x, y) * base);
        board.Draw(dc, theme, s, w);
        dc->SetTransform(base);
    };
    for (const StackWindow& w : board_.Windows()) draw(board_, w, static_cast<float>(w.bounds.left), static_cast<float>(w.bounds.top));

    const std::string target = moving ? drag_->spot : std::string();
    const bool        lands  = moving && std::none_of(no_room_.begin(), no_room_.end(), [&](size_t i) { return i == drag_->panel; });
    for (const Spot& spot : kSpots) {
        const float edge = kPanelMarginDip * s, w = kSpotW * s, h = kSpotH * s;
        const float x = ToastSpotCenter(spot.spot)  ? (area.left + area.right - w) * 0.5f
                        : ToastSpotRight(spot.spot) ? area.right - edge - w
                                                    : area.left + edge;
        const float y = ToastSpotTop(spot.spot) ? area.top + edge : area.bottom - edge - h;
        const D2D1_RECT_F r = D2D1::RectF(std::round(x), std::round(y), std::round(x + w), std::round(y + h));
        if (target == spot.key) {
            if (!lands) DrawSpot(r, Tr(L"No room here"), true);
            continue;
        }
        // Its name under the card (a small display at a high scale) would show in part.
        if (!moving && Overlap(last_card, D2D1::RectF(r.left, (r.top + r.bottom) * 0.5f - 11 * s, r.right, (r.top + r.bottom) * 0.5f + 11 * s)))
            continue;
        if (std::none_of(shown_.begin(), shown_.end(), [&](const Shown& o) { return Overlap(o.rect, r); })) DrawSpot(r, Tr(spot.name), false);
    }

    const float radius = theme.size.radius_card() * s;
    if (moving) {
        for (const Shown& o : shown_)
            if (o.panel == drag_->panel) DrawSpot(o.rect, Tr(kSpots[IndexOf(o.spot)].name), true);
        if (!lands) drag_->spot.clear();
        const Panel&           p   = panels_[drag_->panel];
        const ombra::HudPanel  how = edit_.Get(drag_->panel);
        carried_.Set({0, {{p.addon, p.id, p.dir, "top_left", false, true, p.panel, ombra::HudScale(how.size), how.opacity, how.content_opacity}}});
        carried_.Place(theme, RECT{0, 0, 1 << 16, 1 << 16}, s);
        for (const StackWindow& w : carried_.Windows()) {
            const float pw = static_cast<float>(w.bounds.right - w.bounds.left), ph = static_cast<float>(w.bounds.bottom - w.bounds.top);
            const float x = std::round(mouse_.x - (std::min)(drag_->grab.x, pw)), y = std::round(mouse_.y - (std::min)(drag_->grab.y, ph));
            draw(carried_, w, x, y);
            Paint{dc, theme, s}.Stroke(D2D1::RectF(x, y, x + pw, y + ph), radius, Mark(), 2.0f);
        }
    } else {
        for (const Shown& o : shown_) {
            // Mark for both, not the theme's focus color: it is dark in the light theme, and so is many a game.
            if (o.panel == focused_) Paint{dc, theme, s}.Stroke(o.rect, radius, Mark(), 3.5f);
            else if (o.panel == selected_) Paint{dc, theme, s}.Stroke(o.rect, radius, Mark(), 2.0f);
        }
        DrawCard();
        // One that went away or off mustn't come back with the keys.
        for (auto& [name, control] : controls_)
            if (!control->enabled || std::find(live_.begin(), live_.end(), control.get()) == live_.end()) control->focused = control->focus_visible = false;
        // The spots were drawn around the card as it was.
        if (card_.top != last_card.top || card_.bottom != last_card.bottom || card_.left != last_card.left) host_->RequestRepaint();
    }
    theme.SetFontScale(s);
    dc_    = nullptr;
    theme_ = nullptr;
}

void HudScreen::DrawCard() {
    struct Row {
        size_t panel;
        bool   no_room;
    };
    std::vector<Row> rows;
    if (!selected_) {
        for (size_t i : no_room_) rows.push_back({i, true});
        for (const ombra::HudPlace& p : edit_.Places())
            if (p.how.hidden) rows.push_back({p.panel, false});
    }
    const float note = selected_ ? ClipsNoteHeight() : 0;
    const bool  full = selected_ && std::find(no_room_.begin(), no_room_.end(), *selected_) != no_room_.end();
    const float fixed = kCardTop + kHead + (InGame() ? kGameRow : 0) + kFoot + (problem_.empty() ? 0 : kNote + kAfter);
    const float room  = Height(area_) / s_ - 2 * kPanelMarginDip;
    const size_t max_rows = static_cast<size_t>((std::clamp)((room - fixed - kGap - kListHead - kAfter - kNote) / kListRow, 1.0f, static_cast<float>(kListMax)));
    const size_t more     = rows.size() > max_rows ? rows.size() - max_rows : 0;
    rows.resize(rows.size() - more);

    float h = fixed;
    if (selected_) h += kGap + kNameRow + kRow * kOptionRows + note + (full ? kListRow : 0) + kAfter;
    if (!rows.empty()) h += kGap + kListHead + kListRow * static_cast<float>(rows.size()) + (more ? kNote : 0) + kAfter;
    if (panels_.empty()) h += kNote + kAfter;

    // Smaller, fonts too, on a display it wouldn't fit (1366x768 at 200%).
    cs_ = s_ * (std::min)({1.0f, room / h, (Width(area_) / s_ - 2 * kPanelMarginDip) / kCardW});
    theme_->SetFontScale(cs_);
    const float left = std::round((area_.left + area_.right - kCardW * cs_) * 0.5f), top = std::round((area_.top + area_.bottom - h * cs_) * 0.5f);
    card_ = D2D1::RectF(left, top, left + std::round(kCardW * cs_), top + std::round(h * cs_));

    const ColorRoles& c = theme_->color;
    const Paint p{dc_, *theme_, cs_};
    const float radius = theme_->size.radius_panel() * cs_;
    card_shadow_.Draw(dc_, *theme_, cs_, card_, radius);
    p.Fill(card_, radius, c.panel);
    p.Stroke(card_, radius, c.line_strong);

    const float x = kCardPad, right = kCardW - kCardPad;
    float y = kCardTop;
    Text(Tr(L"Arrange your HUD"), TypeRole::Title, x, y, kInner - 40, 24, c.text);
    auto& close    = Get<IconButtonControl>("close");
    close.glyph    = IconButtonControl::Glyph::Icon;
    close.icon     = IconType::Close;
    close.on_click = [this] { Leave(); };
    const float close_w = close.Measure(LayoutConstraints{}, LayoutContext{cs_, theme_}).width / cs_;
    Text(Tr(L"Drag a panel to another spot, or click it to change it."), TypeRole::Caption, x, y + 24, kInner, 18, c.text3);
    y += kHead;
    if (InGame()) {
        const float label = p.TextW(Tr(L"Layout for"), TypeRole::Body) / cs_ + 1;
        Text(Tr(L"Layout for"), TypeRole::Body, x, y, label, 28, c.text);
        auto& seg = Get<SegmentedControl>("game");
        std::wstring name = game_name_;
        // A long game name gives way to the row's label.
        for (;;) {
            seg.options = {Tr(L"All games"), TrF(L"Only {0}", {name})};
            if (name.size() < 4 || seg.Measure(LayoutConstraints{}, LayoutContext{cs_, theme_}).width <= (kInner - label - 12) * cs_) break;
            if (name.back() == L'\u2026') name.pop_back();
            name.back() = L'\u2026';
        }
        seg.selected  = edit_.OnlyThisGame() ? 1 : 0;
        seg.on_change = [this](int i) { edit_.SetOnlyThisGame(i == 1); };
        PutRight(seg, right, y + 14);
        y += kGameRow;
    }
    if (panels_.empty()) {
        Text(InGame() ? Tr(L"None of your add-ons has a panel for this game.") : Tr(L"None of your add-ons has a panel."), TypeRole::Body, x, y, kInner,
             kNote, c.text2);
        y += kNote + kAfter;
    }
    if (selected_) DrawOptions(y);
    if (!rows.empty()) {
        Divider(y);
        y += kGap;
        Text(Tr(L"Hidden"), TypeRole::Label, x, y, kInner, 20, c.text);
        y += kListHead;
        for (const Row& row : rows) {
            const size_t i  = row.panel;
            const Panel& pl = panels_[i];
            auto& show = Button("show:" + pl.addon + "/" + pl.id, Tr(row.no_room ? N_(L"Move") : N_(L"Show")), ButtonControl::Kind::Secondary,
                                [this, i, move = row.no_room] {
                                    problem_.clear();
                                    if (move) {
                                        to_room_ = i;  // the next Draw can measure
                                        return;
                                    }
                                    edit_.Change(i, [](ombra::HudPanel& how) { how.hidden = false; });
                                    Select(i);
                                });
            show.in_row = true;
            show.icon   = row.no_room ? IconType::None : IconType::Plus;
            const float w = kInner - PutRight(show, right, y + 20) - theme_->size.space_md();
            const std::wstring under = row.no_room ? Tr(L"No room in its spot") : pl.title.empty() ? std::wstring() : pl.name;
            Text(Title(i), TypeRole::Body, x, under.empty() ? y + 11 : y + 3, w, 18, c.text);
            if (!under.empty()) Text(under, TypeRole::Caption, x, y + 21, w, 16, c.text3);
            y += kListRow;
        }
        if (more) {
            Text(TrF(L"And {0} more", {std::to_wstring(more)}), TypeRole::Caption, x, y, kInner, 16, c.text3);
            y += kNote;
        }
        y += kAfter;
    }
    if (!problem_.empty()) {
        Text(problem_, TypeRole::Caption, x, y, kInner, 16, c.danger);
        y += kNote + kAfter;
    }

    Divider(y);
    const float cy    = y + 28;
    const bool  dirty = edit_.Dirty();
    auto& reset     = Button("reset", Tr(L"Reset layout"), ButtonControl::Kind::Secondary, [this] { edit_.Reset(); });
    reset.enabled   = !panels_.empty();
    PutLeft(reset, x, cy);
    auto& discard   = Button("discard", Tr(L"Discard"), ButtonControl::Kind::Secondary, [this] {
        edit_.Discard();
        problem_.clear();
    });
    auto& save      = Button("save", Tr(L"Save"), ButtonControl::Kind::Primary, [this] { Save(); });
    discard.enabled = save.enabled = dirty && !saving_;
    const float save_w = save.Measure(LayoutConstraints{}, LayoutContext{cs_, theme_}).width / cs_;
    PutRight(discard, right - save_w - 8, cy);
    PutRight(save, right, cy);
    PutLeft(close, right - close_w + 6, kCardTop + 12);  // last in the Tab order
}

std::wstring HudScreen::ClipsNote() const {
    return TrF(L"Not now: Record is set to {0}, which leaves panels out.", {Tr(target_ == "window" ? N_(L"One window") : N_(L"The game"))});
}

// Two lines where a language needs them.
float HudScreen::ClipsNoteHeight() const {
    if (target_ == "monitor") return 0;
    const float scale = card_.right > card_.left ? cs_ : s_;  // what the fonts are at
    return Paint{dc_, *theme_, scale}.TextW(ClipsNote(), TypeRole::Caption) > (kInner - 4) * scale ? kNote * 2 - 4 : kNote;
}

void HudScreen::DrawOptions(float& y) {
    const size_t          i   = *selected_;
    const Panel&          pl  = panels_[i];
    const ombra::HudPanel how = edit_.Get(i);
    const ColorRoles&     c   = theme_->color;
    const float           x = kCardPad, right = kCardW - kCardPad;
    Divider(y);
    y += kGap;
    Text(Title(i), TypeRole::Label, x, y, kInner, 20, c.text);
    y += kNameRow;
    if (std::find(no_room_.begin(), no_room_.end(), i) != no_room_.end()) {
        auto& move  = Button("move", Tr(L"Move"), ButtonControl::Kind::Secondary, [this, i] {
            problem_.clear();
            to_room_ = i;  // the next Draw can measure
        });
        move.in_row = true;
        const float w = kInner - PutRight(move, right, y + 14) - theme_->size.space_md();
        Paint{dc_, *theme_, cs_}.Text(Tr(L"Not shown: its spot has no room for it."), TypeRole::Caption, R(x, y - 3, w, 34), c.warning, {.wrap = true});
        y += kListRow;
    }
    const auto row = [&](const std::wstring& label, Control& control) {
        const float w = PutRight(control, right, y + 14);
        Text(label, TypeRole::Body, x, y, kInner - w - theme_->size.space_sm(), 28, c.text2);
        y += kRow;
    };
    const auto change = [this, i](auto set) { edit_.Change(i, set); };

    auto& size     = Get<SegmentedControl>("size");
    size.options   = {Tr(L"Small"), TrC(L"panel size", L"Medium"), Tr(L"Large")};
    size.selected  = static_cast<int>(how.size);
    size.on_change = [change](int v) { change([v](ombra::HudPanel& h) { h.size = static_cast<ombra::HudSize>(v); }); };
    row(Tr(L"Size"), size);

    auto& look     = Get<SegmentedControl>("look");
    look.options   = {Tr(L"Attached"), Tr(L"Floating")};
    look.selected  = how.attached ? 0 : 1;
    look.on_change = [change](int v) { change([v](ombra::HudPanel& h) { h.attached = v == 0; }); };
    row(Tr(L"Look"), look);

    // Back on the add-on's own value, nothing is stored: it follows the add-on again.
    const auto percent = [&](const char* name, double min, double own, const std::optional<double>& set, std::optional<double> ombra::HudPanel::*field) -> SliderControl& {
        auto& slider     = Get<SliderControl>(name);
        slider.min       = min;
        slider.max       = 100;
        slider.step      = 1;
        slider.suffix    = L"%";
        slider.mark      = own;
        slider.live      = true;
        slider.width_dip = 170;
        slider.value     = set ? std::round(*set * 100) : own;
        slider.on_change = [change, own, field](double v) {
            change([&](ombra::HudPanel& h) { h.*field = v == own ? std::nullopt : std::optional(v / 100); });
        };
        return slider;
    };
    row(Tr(L"Background"), percent("background", 0, pl.own_background, how.opacity, &ombra::HudPanel::opacity));
    row(Tr(L"Opacity"), percent("opacity", 100 * ombra::kHudContentOpacityMin, pl.own_opacity, how.content_opacity, &ombra::HudPanel::content_opacity));

    auto& clips     = Get<SwitchControl>("clips");
    clips.on        = how.in_clips;
    clips.enabled   = target_ == "monitor";
    clips.on_change = [change](bool on) { change([on](ombra::HudPanel& h) { h.in_clips = on; }); };
    row(Tr(L"Show in clips"), clips);
    if (!clips.enabled) {
        const float h = ClipsNoteHeight();
        Paint{dc_, *theme_, cs_}.Text(ClipsNote(), TypeRole::Caption, R(x, y - 5, kInner, h - 2), c.text3, {.wrap = true});
        y += h;
    }
    auto& hide  = Button("hide", Tr(L"Hide"), ButtonControl::Kind::Secondary, [this, i] { Hide(i); });
    hide.in_row = true;
    hide.icon   = IconType::EyeOff;
    row(Tr(L"Take off the screen"), hide);
    y += kAfter;
}

void HudScreen::Select(std::optional<size_t> panel) {
    if (selected_ != panel) problem_.clear();
    selected_ = panel;
}

void HudScreen::Hide(size_t panel) {
    edit_.Change(panel, [](ombra::HudPanel& how) { how.hidden = true; });
    if (focused_ == panel) focused_.reset();
    Select(std::nullopt);  // the list to put it back from
}

bool HudScreen::OnMouseMove(D2D1_POINT_2F pt) {
    mouse_ = pt;
    if (drag_) {
        if (!drag_->moving && std::hypot(pt.x - drag_->from.x, pt.y - drag_->from.y) > kDragStart * s_) drag_->moving = true;
        return drag_->moving;
    }
    bool repaint = false;
    for (Control* c : live_) repaint |= c->OnMouseMove(pt);
    return repaint;
}

bool HudScreen::OnMouseDown(D2D1_POINT_2F pt) {
    mouse_ = pt;
    focused_.reset();
    drag_.reset();
    const std::vector<Control*> live = live_;  // a click may change what is there
    bool hit = false;
    for (Control* c : live) {
        if (hit) c->focused = c->focus_visible = false;
        else hit = c->OnMouseDown(pt);
    }
    if (hit || PointIn(card_, pt)) return true;
    for (const Shown& o : shown_) {
        if (!PointIn(o.rect, pt)) continue;
        Select(o.panel);
        drag_ = Drag{o.panel, pt, D2D1::Point2F(pt.x - o.rect.left, pt.y - o.rect.top)};
        return true;
    }
    Select(std::nullopt);
    return true;
}

void HudScreen::OnMouseUp(D2D1_POINT_2F pt) {
    const std::vector<std::shared_ptr<Control>> all = [&] {  // a slider's change may come now
        std::vector<std::shared_ptr<Control>> v;
        for (auto& [name, c] : controls_) v.push_back(c);
        return v;
    }();
    for (const auto& c : all) c->OnMouseUp(pt);
    if (!drag_) return;
    const Drag d = *std::exchange(drag_, std::nullopt);
    if (!d.moving || d.spot.empty() || (pt.x == -1 && pt.y == -1)) return;
    // Put down in the spot it was in, one that names none goes on naming none.
    const bool same = ParseToastSpot(d.spot) == SpotOf(edit_.Get(d.panel));
    HudEdit moved = edit_;
    moved.Move(d.panel, same ? std::string() : d.spot, d.before);
    // Back where it was isn't an edit, though the list behind the spots may differ.
    const auto in_spot = [&](const HudEdit& edit) {
        std::vector<size_t> order;
        for (const ombra::HudPlace& p : edit.Places())
            if (!p.how.hidden && SpotOf(p.how) == ParseToastSpot(d.spot)) order.push_back(p.panel);
        return order;
    };
    if (!same || in_spot(moved) != in_spot(edit_)) edit_ = std::move(moved);
}

CursorKind HudScreen::CursorAt(D2D1_POINT_2F pt) const {
    if (Dragging()) return CursorKind::Move;
    for (const Control* c : live_)
        if (const CursorKind k = c->CursorAt(pt); k != CursorKind::Arrow) return k;
    if (PointIn(card_, pt)) return CursorKind::Arrow;
    for (const Shown& o : shown_)
        if (PointIn(o.rect, pt)) return CursorKind::Move;
    return CursorKind::Arrow;
}

void HudScreen::Escape() {
    if (drag_) {
        drag_.reset();
        return;
    }
    Leave();
}

void HudScreen::Leave() {
    if (saving_) {  // the answer decides, also for a change undone since: it is being stored
        leaving_ = true;
        return;
    }
    if (!edit_.Dirty()) return host_->SwitchScreen(ActiveScreen::Home);
    host_->ShowModal(Tr(L"Leave without saving?"), Tr(L"Your changes to the layout will be lost."), true,
                     [this] { host_->SwitchScreen(ActiveScreen::Home); }, nullptr, ModalButtons{N_(L"Leave"), N_(L"Keep editing")});
}

void HudScreen::Save() {
    if (saving_) return;
    saving_ = true;
    problem_.clear();
    const ombra::HudLayout sent  = edit_.Layout();
    const JsonValue        value = ombra::SerializeHudLayout(sent);
    JsonValue              patch = JsonValue::MakeObject();
    patch.Set("ui.hud_layout", value);
    host_->RequestSetConfigAsync(patch, [this, sent, value, opened = opened_](std::optional<JsonValue> reply) {
        const JsonValue* ok    = reply ? reply->Find("ok") : nullptr;
        const bool       saved = ok && ok->type == JsonValue::Type::Bool && ok->b;
        if (saved && on_saved) on_saved(value);
        if (opened != opened_) return;
        saving_ = false;
        const bool leave = std::exchange(leaving_, false);
        if (saved) edit_.Saved(sent);
        else problem_ = Tr(L"The layout couldn't be saved. Try again.");
        host_->RequestRepaint();
        if (saved && leave) Leave();
    });
}

void HudScreen::MoveFocus(bool back) {
    std::vector<size_t>   panels;
    std::vector<Control*> controls;
    for (const Shown& o : shown_) panels.push_back(o.panel);
    for (Control* c : live_)
        if (c->enabled && c->visible) controls.push_back(c);
    const int n = static_cast<int>(panels.size() + controls.size());
    if (!n || drag_) return;
    int at = back ? 0 : -1;
    for (size_t i = 0; i < panels.size(); ++i)
        if (panels[i] == focused_) at = static_cast<int>(i);
    for (size_t i = 0; i < controls.size(); ++i)
        if (controls[i]->focused) at = static_cast<int>(panels.size() + i);
    const size_t to = static_cast<size_t>((at + (back ? n - 1 : 1)) % n);
    focused_.reset();
    for (Control* c : controls) c->focused = c->focus_visible = false;
    if (to < panels.size()) focused_ = panels[to];
    else controls[to - panels.size()]->focused = controls[to - panels.size()]->focus_visible = true;
}

bool HudScreen::OnKeyDown(UINT vk) {
    if (drag_) return false;
    if (!focused_) {
        const std::vector<Control*> live = live_;
        for (Control* c : live)
            if (c->focused && c->enabled) return c->OnKeyDown(vk);
        return false;
    }
    const size_t i = *focused_;
    if (vk == VK_RETURN || vk == VK_SPACE) {
        Select(i);
        return true;
    }
    if (vk == VK_DELETE) {
        Hide(i);
        return true;
    }
    int at = IndexOf(SpotOf(edit_.Get(i)));
    if (vk == VK_LEFT && at >= 2) at -= 2;
    else if (vk == VK_RIGHT && at < 4) at += 2;
    else if (vk == VK_UP && at % 2) --at;
    else if (vk == VK_DOWN && at % 2 == 0) ++at;
    else return vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN;
    edit_.Move(i, kSpots[at].key, std::nullopt);
    return true;
}

Control* HudScreen::FocusedForTest() const {
    for (Control* c : live_)
        if (c->focused) return c;
    return nullptr;
}

std::optional<D2D1_RECT_F> HudScreen::PanelRect(const std::string& id) const {
    for (const Shown& o : shown_)
        if (panels_[o.panel].id == id) return o.rect;
    return std::nullopt;
}

}  // namespace ombra_ui
