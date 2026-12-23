#include "steam_dashboard.h"

#include "steam_client.h"
#include "ui.h"
#include "usb_storage.h"
#include "../trt/bridge_steam.h"

#include <unordered_map>

namespace longan {

void steam_dashboard::tick_connection(uint64_t now_ms) {
  if (now_ms < next_social_tick_) return;
  next_social_tick_ = now_ms + 250;
  steam_client_tick_social();
}

void steam_dashboard::update(uint64_t now_ms, bool quick_menu) {
  if (now_ms < next_view_update_) return;
  steam_account_snapshot acct;
  steam_social_snapshot social;
  std::vector<steam_library_item> items;
  const uint64_t previous_revision = library_revision_;
  if (!steam_client_try_dashboard_snapshot(&acct, &social, &library_revision_, &items)) {
    next_view_update_ = now_ms + 50;
    return;
  }
  next_view_update_ = now_ms + 250;
  sign_in_qr_ = acct.busy ? std::move(acct.qr_url) : std::string{};
  ui_set_steam_account(acct.signed_in, acct.steamid64,
      host_u82ws(acct.persona.empty() ? acct.account_name : acct.persona),
      host_u82ws(acct.status_line));

  if (previous_revision != library_revision_) {
    std::vector<ui_steam_item> rows;
    rows.reserve(items.size());
    for (const auto& item : items) {
      rows.push_back({host_u82ws(item.title), item.app_id, host_u82ws(item.size_str),
                      item.installed, item.downloading, item.queued, item.download_pct,
                      host_u82ws(item.status_text), host_u82ws(item.install_dir)});
    }
    ui_set_steam_items(std::move(rows));
  }

  std::vector<ui_steam_friend> ui_friends;
  if (social.friends_loaded) {
    ui_friends.reserve(social.friends.size());
    for (const auto& friend_info : social.friends) {
      const auto name=friend_info.name.empty() ?
          L"Steam friend" : host_u82ws(friend_info.name);
      ui_friends.push_back({name, friend_info.state, host_u82ws(friend_info.game)});
    }
  } else if (acct.signed_in && quick_menu) {
    const int nf=trt_steam_get_friend_count();
    for (int i=0; i<nf; ++i) {
      trt_steam_friend_info fi{};
      if (trt_steam_get_friend_at(i,&fi)!=0)
        ui_friends.push_back({host_u82ws(fi.persona),fi.state,host_u82ws(fi.game_name)});
    }
  }
  ui_set_steam_friends(ui_friends);
  std::vector<std::wstring> notifications;
  notifications.reserve(social.notifications.size());
  std::unordered_map<uint64_t, const std::string*> friend_names;
  if (!social.notifications.empty()) {
    for (const auto& friend_info : social.friends)
      friend_names.emplace(friend_info.id, &friend_info.name);
  }
  for (const auto& event : social.notifications) {
    const auto person = friend_names.find(event.friend_id);
    auto notice = host_u82ws(event.text);
    if (person != friend_names.end() && !person->second->empty())
      notice += L" from " + host_u82ws(*person->second);
    if (event.id>last_notification_) {
      last_notification_=event.id;
      ui_toast(notice,4.5f);
    }
    notifications.push_back(std::move(notice));
  }
  ui_set_steam_social(host_u82ws(social.status), social.friends_loaded, social.needs_relink,
                             std::move(notifications));


  if (!quick_menu) return;
  std::vector<ui_steam_ach> ui_achs;
  const int na = trt_steam_get_achievement_count();
  for (int i = 0; i < na; ++i) {
    trt_steam_achievement_info ai{};
    if (trt_steam_get_achievement_at(i, &ai) != 0) {
      ui_achs.push_back(
          {host_u82ws(ai.name), ai.achieved, ai.cur_progress, ai.max_progress});
    }
  }
  ui_set_steam_achievements(ui_achs);
}


} // namespace longan
