// FW-COSMETICS's rows for gui_actions.cpp, one per control: {"file.cpp", "Label", "op:..."},
#ifdef FW_GUI_ACTIONS
{"cosmetics_panel.cpp", "Show on selected display", "op:display.set_slot"},
{"cosmetics_panel.cpp", "Show copy on selected display", "op:display.set_slot"},
{"cosmetics_panel.cpp", "Make a copy", "op:create"},
{"cosmetics_panel.cpp", "Remove copy", "op:cosmetics.remove_copy"},
{"cosmetics_panel.cpp", "Open equip slots", "op:file.set_value"},
{"cosmetics_panel.cpp", "Open heraldry", "view:the assistant reads the heraldry table with find {kinds:[\"file\"]}"},
#endif
#ifdef FW_GUI_FIELD_ACTIONS
{"cosmetics_panel.cpp", "Display name", "op:set_fields"},
#endif
