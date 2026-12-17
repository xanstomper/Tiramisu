#include "steam_desktop.h"
#include "vendor/stb_image.h"

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Networking.h>
#include <winrt/Windows.Networking.Sockets.h>
#include <winrt/Windows.Security.Cryptography.Certificates.h>
#include <winrt/Windows.Storage.Streams.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <fstream>
#include <mutex>
#include <stop_token>
#include <thread>
#include <utility>

namespace longan {
namespace {

using namespace winrt;
using namespace Windows::Networking;
using namespace Windows::Networking::Sockets;
using namespace Windows::Security::Cryptography::Certificates;
using namespace Windows::Storage::Streams;

constexpr size_t max_events = 96;
constexpr uint32_t max_frame_size = 1024 * 1024;
using input_event = std::array<uint8_t, 6>;

struct desktop_pairing {
  std::string host;
  uint16_t port = 0;
  std::string pin;
  std::string token;
};

std::mutex g_mu;
std::shared_ptr<const steam_desktop_frame> g_frame;
std::wstring g_status = L"Connecting to Steam…";
std::vector<input_event> g_pending;
steam_desktop_controls g_previous;
bool g_input_ready = false;
std::atomic<bool> g_finished{true};
bool g_selected = false;
std::jthread g_worker;

bool is_digest(const std::string& value) {
  return value.size() == 64 && value.find_first_not_of("0123456789abcdef") == std::string::npos;
}

desktop_pairing read_pairing(const std::string& state) {
  desktop_pairing pairing;
  if (state.empty()) return pairing;
  std::ifstream file(state + "\\steam-desktop.ini");
  std::array<char, 160> line{};
  while (file.getline(line.data(), line.size())) {
    std::string text(line.data());
    const auto separator = text.find('=');
    if (separator == std::string::npos) continue;
    const auto key = text.substr(0, separator);
    const auto value = text.substr(separator + 1);
    if (key == "host" && value.size() <= 15 &&
        value.find_first_not_of("0123456789.") == std::string::npos) pairing.host = value;
    else if (key == "port") {
      unsigned port = 0;
      const auto result = std::from_chars(value.data(), value.data() + value.size(), port);
      if (result.ec == std::errc{} && result.ptr == value.data() + value.size() && port && port <= 65535)
        pairing.port = static_cast<uint16_t>(port);
    } else if (key == "sha256" && is_digest(value)) pairing.pin = value;
    else if (key == "token" && is_digest(value)) pairing.token = value;
  }
  return pairing;
}

void set_status(const wchar_t* status) {
  std::lock_guard lock(g_mu);
  g_status = status;
}

bool read_full(const DataReader& reader, uint32_t size) {
  return reader.LoadAsync(size).get() == size;
}

std::string certificate_hash(const StreamSocket& socket) {
  const auto certificate = socket.Information().ServerCertificate();
  if (!certificate) return {};
  const auto hash = certificate.GetHashValue(L"SHA256");
  constexpr char hex[] = "0123456789abcdef";
  std::string result;
  for (const uint8_t byte : hash) {
    result.push_back(hex[byte >> 4]);
    result.push_back(hex[byte & 15]);
  }
  return result;
}

bool decode_frame(const std::vector<uint8_t>& jpeg) {
  int width = 0, height = 0, channels = 0;
  const int length = static_cast<int>(jpeg.size());
  if (!stbi_info_from_memory(jpeg.data(), length, &width, &height, &channels) ||
      width <= 0 || height <= 0 || width > 1280 || height > 720) return false;
  std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> rgba(
      stbi_load_from_memory(jpeg.data(), length, &width, &height, &channels, 4),
      stbi_image_free);
  if (!rgba) return false;
  auto frame = std::make_shared<steam_desktop_frame>();
  frame->width = static_cast<unsigned>(width);
  frame->height = static_cast<unsigned>(height);
  frame->bgra.resize(static_cast<size_t>(width) * height * 4);
  for (size_t i = 0; i < frame->bgra.size(); i += 4) {
    frame->bgra[i] = rgba.get()[i + 2];
    frame->bgra[i + 1] = rgba.get()[i + 1];
    frame->bgra[i + 2] = rgba.get()[i];
    frame->bgra[i + 3] = 255;
  }
  std::lock_guard lock(g_mu);
  g_frame = std::move(frame);
  g_input_ready = true;
  return true;
}

void stream_desktop(std::stop_token stop, const desktop_pairing& pairing) {
  StreamSocket socket;
  std::stop_callback interrupt(stop, [&socket]() noexcept {
    try { socket.Close(); } catch (...) {}
  });
  if (stop.stop_requested()) return;
  auto control = socket.Control();
  control.NoDelay(true);
  // The generated host certificate is self-signed. The pin below is checked
  // before authentication or any input is transmitted.
  control.IgnorableServerCertificateErrors().Append(ChainValidationResult::Untrusted);
  control.IgnorableServerCertificateErrors().Append(ChainValidationResult::InvalidName);
  socket.ConnectAsync(HostName(to_hstring(pairing.host)), to_hstring(pairing.port),
                      SocketProtectionLevel::Tls12).get();
  if (certificate_hash(socket) != pairing.pin) {
    set_status(L"The PC certificate changed. Replace the Steam pairing file.");
    return;
  }
  DataReader reader(socket.InputStream());
  DataWriter writer(socket.OutputStream());
  reader.ByteOrder(ByteOrder::BigEndian);
  reader.InputStreamOptions(InputStreamOptions::None);
  const std::string hello = "TIRAMISU-STEAM/1 " + pairing.token + "\n";
  writer.WriteBytes(array_view<const uint8_t>(
      reinterpret_cast<const uint8_t*>(hello.data()),
      reinterpret_cast<const uint8_t*>(hello.data() + hello.size())));
  writer.StoreAsync().get();
  if (!read_full(reader, 1) || reader.ReadByte() != 1) {
    set_status(L"The PC rejected pairing. Replace the Steam pairing file.");
    return;
  }
  set_status(L"Waiting for Steam video…");
  std::vector<input_event> outgoing;
  while (!stop.stop_requested()) {
    {
      std::lock_guard lock(g_mu);
      outgoing.swap(g_pending);
    }
    writer.WriteByte(static_cast<uint8_t>(outgoing.size()));
    for (const auto& event : outgoing) writer.WriteBytes(event);
    outgoing.clear();
    writer.StoreAsync().get();
    if (!read_full(reader, 4)) break;
    const uint32_t length = reader.ReadUInt32();
    if (length == 0) continue;
    if (length > max_frame_size || !read_full(reader, length)) break;
    std::vector<uint8_t> jpeg(length);
    reader.ReadBytes(jpeg);
    if (!decode_frame(jpeg)) break;
  }
  if (!stop.stop_requested()) set_status(L"Steam connection ended. Reopen the Steam tab to reconnect.");
}

void worker(std::stop_token stop, desktop_pairing pairing) {
  try {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    stream_desktop(stop, pairing);
    winrt::uninit_apartment();
  } catch (...) {
    if (!stop.stop_requested())
      set_status(L"Could not reach Steam Desktop on your PC. Check that the host is running.");
  }
  {
    std::lock_guard lock(g_mu);
    g_frame.reset();
    g_pending.clear();
    g_previous = {};
    g_input_ready = false;
  }
  g_finished.store(true);
}

void enqueue(input_event event) {
  if (g_pending.size() == max_events) {
    const auto motion = std::find_if(g_pending.begin(), g_pending.end(),
                                     [](const auto& e) { return e[0] == 3; });
    if (motion != g_pending.end()) g_pending.erase(motion);
    else return;
  }
  if (event[0] == 3 && !g_pending.empty() && g_pending.back()[0] == 3)
    g_pending.back() = event;
  else g_pending.push_back(event);
}

} // namespace

void steam_desktop_update(bool active, const std::string& local_state) {
  if (!active) {
    if (g_selected) {
      g_selected = false;
      if (g_worker.joinable()) g_worker.request_stop();
    }
    return;
  }
  if (g_selected || !g_finished.load()) return;
  g_selected = true;
  if (g_worker.joinable()) g_worker.join();
  const auto pairing = read_pairing(local_state);
  if (pairing.host.empty() || !pairing.port || pairing.pin.empty() || pairing.token.empty()) {
    set_status(L"Pair Steam Desktop on your Linux PC to open Steam here.");
    return;
  }
  set_status(L"Connecting to Steam…");
  g_finished.store(false);
  g_worker = std::jthread(worker, pairing);
}

void steam_desktop_input(const steam_desktop_controls& state) {
  std::lock_guard lock(g_mu);
  if (!g_input_ready) return;
  for (size_t i = 0; i < state.keys.size(); ++i) {
    if (state.keys[i] != g_previous.keys[i])
      enqueue({static_cast<uint8_t>(state.keys[i] ? 1 : 2), static_cast<uint8_t>(i)});
  }
  if (state.pointer_inside &&
      (!g_previous.pointer_inside || state.x != g_previous.x || state.y != g_previous.y)) {
    enqueue({3, 0, static_cast<uint8_t>(state.x >> 8), static_cast<uint8_t>(state.x),
                  static_cast<uint8_t>(state.y >> 8), static_cast<uint8_t>(state.y)});
  }
  constexpr uint8_t x11_mouse[] = {1, 3, 2};
  for (size_t i = 0; i < state.mouse.size(); ++i) {
    const bool now = state.pointer_inside && state.mouse[i];
    const bool was = g_previous.pointer_inside && g_previous.mouse[i];
    if (now != was)
      enqueue({static_cast<uint8_t>(now ? 4 : 5), x11_mouse[i]});
  }
  if (state.pointer_inside && state.wheel) {
    const int count = std::clamp(state.wheel / 120, -8, 8);
    for (int i = 0; i < std::abs(count); ++i) enqueue({6, static_cast<uint8_t>(count > 0 ? 4 : 5)});
  }
  g_previous = state;
}

std::shared_ptr<const steam_desktop_frame> steam_desktop_latest() {
  std::lock_guard lock(g_mu);
  return g_frame;
}

std::wstring steam_desktop_status() {
  std::lock_guard lock(g_mu);
  return g_status;
}

} // namespace longan
