// W7-SHARE's rows for gui_actions.cpp, one per control: {"file.cpp", "Label", "op:..."},
#ifdef W7_GUI_ACTIONS
    {"versions_panel.cpp", "Note", "kind:version"},
    {"versions_panel.cpp", "Save note", "kind:version"},
    {"assets_panel.cpp", "Go to", "op:select"},
    {"release_checklist.cpp", "Use the map's name", "kind:publish"},
    {"release_checklist.cpp", "Use this view", "op:publish.thumbnail"},
    {"release_checklist.cpp", "Play", "job:play"},
    {"release_checklist.cpp", "Save version", "op:version.save"},
    {"release_checklist.cpp", "Export", "job:export"},
    {"release_checklist.cpp", "Show the exported file", "view:opens Explorer on the file; job:export's result names it"},
    {"release_checklist.cpp", "Package for players (.zip)", "op:share.zip"},
#endif
#ifdef W7_GUI_FIELD_ACTIONS
    {"versions_panel.cpp", "##version_note", "kind:version"},
#endif
