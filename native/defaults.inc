
#line 3094 "main.cpp"
  // 22 Color theme
  wcscpy(g_set_rows[i].label, L"Color theme");
  g_set_rows[i].is_bool = false; g_set_rows[i].is_choice = true;
  g_set_rows[i].is_int = false;
  wcscpy(g_set_rows[i].value, k_theme_choices[std::clamp(s.theme_preset, 0, 8)]);
  ++i;
  // 23 Background style
  wcscpy(g_set_rows[i].label, L"Theme background");
  g_set_rows[i].is_bool = false; g_set_rows[i].is_choice = true;
  g_set_rows[i].is_int = false;
  wcscpy(g_set_rows[i].value, k_bg_style_choices[std::clamp(s.bg_style, 0, 7)]);
  ++i;
  // 24 Background brightness
  wcscpy(g_set_rows[i].label, L"Background brightness (%)");
  g_set_rows[i].is_bool = false; g_set_rows[i].is_choice = false;
  g_set_rows[i].is_int = true;
  swprintf(g_set_rows[i].value, 64, L"%d", s.bg_brightness);
  ++i;
  // 25 Background animation
  wcscpy(g_set_rows[i].label, L"Background animation");
  set_bool(g_set_rows[i], s.bg_motion);
  ++i;
  wcscpy(g_set_rows[i].label, L"Motion editor");
  wcscpy(g_set_rows[i].value, L"Open");
  g_set_rows[i].is_choice = true;
  ++i;

#line 3123 "main.cpp"
  ++i;
  wcscpy(g_set_rows[i].label, L"Play startup animation");
  set_bool(g_set_rows[i], s.startup_animation);

#line 3217 "main.cpp"
  auto& art = g_set_rows[k_title_background_row];
  art = {};
  wcscpy(art.label, L"Title background");
  wcscpy(art.value, k_title_background_choices[std::clamp(s.title_background, 0, 2)]);
  art.is_choice = true;
