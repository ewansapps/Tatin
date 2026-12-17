hl.monitor({ output = "", mode = "1920x1200@60", position = "auto", scale = 1 })
hl.config({ general = { border_size = 2, gaps_in = 5, gaps_out = 10 }, animations = { enabled = false }, misc = { disable_hyprland_logo = true, disable_splash_rendering = true }, ecosystem = { no_update_news = true, no_donation_nag = true }, input = { kb_layout = "fr" } })
hl.bind("SUPER + F12", hl.dsp.exec_cmd("true"))
