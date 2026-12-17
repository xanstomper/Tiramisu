#pragma once

namespace longan {

struct steam_web_destination {
  const wchar_t* title;
  const wchar_t* detail;
  const wchar_t* url;
};

inline constexpr steam_web_destination steam_web_destinations[] = {
    {L"Store", L"Browse games, sales and your wishlist.", L"https://store.steampowered.com/"},
    {L"Community", L"Explore discussions, guides and game hubs.", L"https://steamcommunity.com/"},
    {L"Friends & Chat", L"Talk to your Steam friends.", L"https://steamcommunity.com/chat/"},
    {L"Workshop", L"Browse community creations and subscriptions.", L"https://steamcommunity.com/workshop/"},
    {L"Profile & Games", L"Open your profile and owned games.", L"https://steamcommunity.com/my/"},
    {L"Account", L"Manage your account, purchases and family settings.", L"https://store.steampowered.com/account/"},
    {L"Support", L"Get help directly from Valve.", L"https://help.steampowered.com/"},
};

}  // namespace longan
