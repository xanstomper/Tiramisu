// Launcher actions shared by pointer, keyboard and gamepad. Only the dashboard
// may enter here. Never send the system's Guide button or power commands.
  void open_find() {
    if(g_setup_active) return;
    g_del_confirm_idx=-1;
    longan::ui_set_delete_confirm(-1);
    longan::console_ui.show(longan::console_page::find,longan::catalog.group);
    longan::ui_sfx_tab();
  }

  void open_game_card() {
    if(g_screen==longan::UI_LIBRARY && longan::catalog.slot(g_selected)<0) { open_find(); return; }
    if (g_selected < 0 || g_selected >= int(g_games.size()) || g_setup_active) return;
    g_del_confirm_idx = -1;
    longan::ui_set_delete_confirm(-1);
    auto& ui = longan::console_ui;
    ui.key = g_games[g_selected].name;
    ui.media = longan::cover_art_appid(ui.key) != 0;
    ui.show(longan::console_page::game);
    longan::ui_sfx_confirm();
  }

  void open_library_drawer(bool manage) {
    if (g_setup_active || (manage && (g_selected<0 || g_selected>=int(g_games.size())))) return;
    auto& ui = longan::console_ui;
    g_del_confirm_idx = -1;
    longan::ui_set_delete_confirm(-1);
    ui.key = manage ? g_games[g_selected].name : std::string{};
    ui.show(manage ? longan::console_page::manage : longan::console_page::sources);
    longan::ui_sfx_confirm();
  }

  void open_guide() {
    g_del_confirm_idx = -1;
    longan::ui_set_delete_confirm(-1);
    auto& ui = longan::console_ui;
    ui.recent_count = std::min(3,g_home.recent_count);
    ui.show(longan::console_page::guide);
    longan::ui_sfx_tab();
  }

  void play_from_shelf(int index) {
    if (index < 0 || index >= int(g_games.size())) return;
    const auto& gm = g_games[index];
    if (gm.is_external && !gm.win32_readable && !gm.usb_id.empty()) {
      longan::usb_storage::start_install_by_id(gm.usb_id, gm.name);
    } else {
      g_pending_launch = {gm.name, {}, {}};
      longan::ui_toast(L"Launching " + u82ws(gm.name) + L"…", 3.0f);
    }
  }

  void activate_dashboard_item(int row) {
    using page = longan::console_page;
    auto& ui = longan::console_ui;
    if (row == -2) return;
    if (row < 0 || row >= ui.count()) { ui.back(); return; }
    if (ui.page==page::find) {
      if(row==49) ui.close();
      else {
        ui.focus=row;
        longan::catalog.key(row);
        refresh_catalog();
      }
      longan::ui_sfx_confirm();
      return;
    }
    if (ui.page == page::sources) {
      ui.close();
      longan::ui_sfx_confirm();
      if (row == 0) {
        longan::ui_library_set_filter(1);
        longan::usb_storage::poll(true);
      } else if (row == 1) {
        longan::usb_storage::begin_folder_picker();
      } else if (row == 2) {
        g_tools_view = tools_view::root;
        g_tool_result.clear();
        longan::ui_set_tools({},0,g_tool_result);
        enter_dashboard(longan::UI_TOOLS);
        sync_tools_list();
      } else if (row == 3) {
        enter_dashboard(longan::UI_STEAM);
        const auto acct = longan::steam_client_account();
        if (!acct.signed_in && !acct.busy && acct.qr_url.empty()) steam_begin();
      } else {
        longan::usb_storage::poll(true);
        rescan_games("manual");
        longan::ui_toast(L"Library rescanned",2.f);
      }
      return;
    }
    if (ui.page == page::guide) {
      const int item = row-ui.recent_count;
      if (item < 0) {
        if (row >= g_home.recent_count) { ui.close(); return; }
        const int game = g_home.games[row];
        enter_dashboard(longan::UI_SHELF);
        g_selected = game;
        open_game_card();
      } else if (item <= 1) {
        enter_dashboard(longan::UI_STEAM);
        longan::ui_console_steam(item == 0);
      } else if (item == 5) {
        ui.show(page::power);
      } else {
        enter_dashboard(longan::UI_SETTINGS);
        sync_settings_rows();
        g_set_selected = item == 2 ? 45 : item == 3 ? 13 : 22;
        longan::ui_set_settings(g_set_rows,g_set_count,g_set_selected);
        longan::ui_settings_focus_sidebar(false);
      }
      return;
    }
    if (ui.page == page::media && row > 0) {
      const int n = longan::cover_art_gallery_size(longan::cover_art_appid(ui.key));
      if (n>0) ui.shot = (ui.shot + n + (row == 1 ? -1 : 1))%n;
      return;
    }
    if (ui.page == page::power || ui.page == page::media) { ui.back(); return; }
    if (g_selected < 0 || g_selected >= int(g_games.size()) || g_games[g_selected].name != ui.key) {
      ui.close();
      return;
    }
    if (ui.page == page::manage) {
      ui.focus = row;
      if (row != 4) {
        g_del_confirm_idx = -1;
        longan::ui_set_delete_confirm(-1);
      }
      if (row == 0) { open_game_card(); return; }
      if (row == 1) cycle_selected_exe(g_selected,1);
      else if (row == 2) cycle_selected_input(g_selected);
      else if (row == 3) cycle_selected_mods(g_selected);
      else if (g_games[g_selected].is_external) {
        const auto& game = g_games[g_selected];
        longan::usb_storage::start_install_by_id(game.usb_id,game.name);
        ui.close();
      } else {
        handle_delete_game(g_selected);
        if (g_del_confirm_idx<0) ui.close();
        return;
      }
      longan::ui_sfx_confirm();
      return;
    }
    auto& history = longan::dashboard_history;
    if (ui.page==page::game && row>=(ui.media?4:3)) {
      auto& record=history.titles[ui.key];
      const auto old=record;
      if(row==(ui.media?4:3)) record.favorite=!record.favorite;
      else record.collection=(record.collection+1)%3;
      if(!history.save()) {
        record=old;
        longan::ui_toast(L"Could not save collection.",3.f);
        return;
      }
      refresh_catalog();
      longan::ui_toast(row==(ui.media?4:3) ? (record.favorite?L"Added to Favorites":L"Removed from Favorites") :
          record.collection==1 ? L"Added to Up next" : record.collection==2 ? L"Marked finished" : L"Removed from collection",2.f);
      if(g_screen==longan::UI_LIBRARY && (longan::catalog.slot(g_selected)<0 ||
                                         g_games[g_selected].name!=ui.key)) ui.close();
      longan::ui_sfx_confirm();
      return;
    }
    if (ui.page == page::framing) {
      if (row == 1) { ui.draft.x = ui.draft.y = 50; return; }
      auto& record = history.titles[ui.key];
      record.x = ui.draft.x;
      record.y = ui.draft.y;
      if (!history.save()) longan::ui_toast(L"Could not save artwork framing.",3.f);
      ui.back();
    } else if (row == 0) {
      ui.close();
      play_from_shelf(g_selected);
    } else if (row == 1) {
      ui.close();
      longan::ui_library_set_filter(0);
      if(longan::catalog.slot(g_selected)<0) { longan::catalog.key(9); refresh_catalog(); }
      longan::catalog.remembered=ui.key;
      enter_dashboard(longan::UI_LIBRARY);
      open_library_drawer(true);
      return;
    } else if (row == 2) {
      ui.draft = history.titles[ui.key];
      ui.show(page::framing);
    } else if (ui.media) {
      longan::cover_art_request_gallery(longan::cover_art_appid(ui.key));
      ui.show(page::media);
    }
    longan::ui_sfx_confirm();
  }
