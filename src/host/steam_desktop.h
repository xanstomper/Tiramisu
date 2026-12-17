#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace longan {

struct steam_desktop_frame {
  unsigned width;
  unsigned height;
  std::vector<uint8_t> bgra;
};

struct steam_desktop_controls {
  std::array<bool, 256> keys{};
  std::array<bool, 3> mouse{};
  bool pointer_inside = false;
  uint16_t x = 0;
  uint16_t y = 0;
  int wheel = 0;
};

void steam_desktop_update(bool active, const std::string& local_state);
void steam_desktop_input(const steam_desktop_controls& controls);
std::shared_ptr<const steam_desktop_frame> steam_desktop_latest();
std::wstring steam_desktop_status();

} // namespace longan
