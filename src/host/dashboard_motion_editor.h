#pragma once
#include "dashboard_motion_store.h"
#include <vector>
namespace longan::motion {
enum class Action { field, toggle, background, cadence, style, save, load, apply, cancel };
struct Row {
  Action action;
  int index;
  const wchar_t* label;
};
struct Editor {
  int tab = 0, cursor = 0;
  static constexpr const wchar_t* tabs[] = {L"Backgrounds", L"Interactions", L"Motion", L"Advanced",
                                            L"Presets"};
  std::wstring message;
  void open() {
    session.begin();
    tab = 0;
    cursor = session.draft.effect;
    message.clear();
  }
  std::vector<Row> rows() const {
    std::vector<Row> result;
    auto add = [&](int n) { result.push_back({Action::field, n, fields[n].label}); };
    const int e = session.draft.effect;
    if (tab == 0)
      for (int i = 0; i < background_count; i++)
        result.push_back({Action::background, i, backgrounds[i]});
    if (tab == 1)
      for (int i = 0; i < interaction_count; i++)
        result.push_back({Action::toggle, i, interactions[i]});
    if (tab == 2) {
      result.push_back({Action::cadence, 0, L"Gentle spring"});
      result.push_back({Action::cadence, 1, L"Snappy spring"});
      if (e != classic) {
        add(2);
        add(9);
      }
      add(14);
      add(15);
      add(13);
    }
    if (tab == 3)
      add(18);
    if (tab == 3 && e != classic) {
      add(1);
      add(19);
      add(20);
      add(3);
      add(4);
      if (e == aurora || e == silk || e == threads || e == orb || e == lightning || e == ether ||
          e == veil || e == chrome || e == glitch || e == particles || e == metal || e == waves ||
          e == prism || e == vortex)
        add(5);
      if (e != particles && e != vortex)
        add(6);
      if (e == particles || e == vortex)
        add(7);
      if (e == pixels || e == dither)
        add(8);
      if (e != pixels && e != dither)
        add(10);
      add(11);
      add(12);
      add(17);
    }
    if (tab == 4) {
      result.push_back({Action::style, 0, L"Classic background"});
      result.push_back({Action::style, 1, L"Moonstone silk"});
      result.push_back({Action::style, 2, L"Aurora glass"});
      result.push_back({Action::style, 3, L"Iridescent chrome"});
    }
    if (tab == 4)
      for (int i = 1; i <= 3; i++) {
        result.push_back({Action::save, i, L"Save draft to slot"});
        result.push_back({Action::load, i, L"Preview saved slot"});
      }
    result.push_back({Action::apply, 0, L"Apply changes"});
    result.push_back({Action::cancel, 0, L"Cancel"});
    return result;
  }
  int first() const { return std::clamp(cursor - 3, 0, std::max(0, int(rows().size()) - 7)); }
  void select_tab(int n) {
    tab = (n + 5) % 5;
    cursor = 0;
    message.clear();
  }
  void move(int dir) {
    const auto r = rows();
    cursor = std::clamp(cursor + dir, 0, int(r.size()) - 1);
    if (r[cursor].action == Action::background)
      session.draft.effect = r[cursor].index;
  }
  std::wstring value(Row row) const {
    const Config& c = session.draft;
    switch (row.action) {
      case Action::background:
        return row.index == c.effect ? L"Previewing" : L"";
      case Action::toggle:
        return c.flags & (1 << row.index) ? L"On" : L"Off";
      case Action::field: {
        const auto& f = fields[row.index];
        int v = c.*f.member;
        if (row.index == 1)
          return palettes[v];
        if (row.index == 18) {
          constexpr const wchar_t* themes[] = {
              L"Use dashboard setting", L"Champagne", L"Azure",  L"Crimson", L"Emerald",
              L"Ultraviolet",           L"Sunset",    L"Sakura", L"Ghost", L"Graphite", L"Christmas",
              L"Halloween", L"Midnight", L"Northern Lights"};
          return themes[v + 1];
        }
        if (row.index == 19 || row.index == 20) {
          constexpr const wchar_t* tints[] = {L"From palette", L"Pearl",  L"Glacier",
                                              L"Cobalt",       L"Orchid", L"Rose",
                                              L"Amber",        L"Jade",   L"Graphite"};
          return tints[v];
        }
        if (row.index == 12) {
          constexpr const wchar_t* q[] = {L"Low", L"Balanced", L"High"};
          return q[v];
        }
        if (f.hi == 1)
          return v ? L"On" : L"Off";
        return std::to_wstring(v);
      }
      case Action::save:
      case Action::load:
        return std::to_wstring(row.index);
      default:
        return L"";
    }
  }
  void activate(int direction, bool explicitPress) {
    auto r = rows();
    auto row = r[std::clamp(cursor, 0, int(r.size()) - 1)];
    auto& c = session.draft;
    switch (row.action) {
      case Action::background:
        c.effect = row.index;
        break;
      case Action::toggle:
        c.flags ^= 1 << row.index;
        break;
      case Action::field: {
        const auto& f = fields[row.index];
        int& v = c.*f.member;
        v = f.hi == 1 ? !v : std::clamp(v + direction * f.step, f.lo, f.hi);
        break;
      }
      case Action::cadence:
        c.spring = row.index ? 19 : 9;
        c.damping = row.index ? 78 : 97;
        break;
      case Action::style: {
        if (!explicitPress)
          break;
        int reduce = c.reduced;
        c = Config{};
        c.reduced = reduce;
        if (row.index) {
          constexpr int styles[] = {classic, silk, aurora, chrome};
          c.effect = styles[row.index];
          c.flags = (1 << elastic) | (1 << border) | (1 << spotlight) | (1 << focus_glow) |
                    (1 << fluid_tabs) | (1 << glass);
          c.palette = row.index == 1 ? 1 : row.index == 2 ? 5 : 3;
          c.spring = row.index == 2 ? 10 : 14;
        }
        break;
      }
      case Action::save:
        if (explicitPress)
          message = write_config(row.index, c) ? L"Preset saved" : L"Could not save this preset";
        break;
      case Action::load:
        if (explicitPress)
          message = read_config(row.index, c) ? L"Previewing saved preset"
                                              : L"No readable preset in this slot";
        break;
      case Action::apply:
        if (explicitPress) {
          if (write_config(0, c)) {
            session.applied = c;
            session.cancel();
          } else
            message = L"Could not save changes";
        }
        break;
      case Action::cancel:
        if (explicitPress)
          session.cancel();
        break;
    }
  }
};
inline Editor editor;
}  // namespace longan::motion
