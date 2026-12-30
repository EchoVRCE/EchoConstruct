# Use an AI assistant

You get: an assistant, such as Claude, that works in your open map while you watch. This is optional and starts switched
off.

## Connect it

1. Choose **Window**, then **Assistant**, and tick **Let an AI assistant work in the editor**. The same page is in
   **File**, **Settings...**, **Assistant**.
2. Tell your assistant where to find the editor. For Claude Code, run this once in a terminal, with your own folder:
   `claude mcp add -s user echoconstruct -- "<editor folder>\echoconstruct-mcp.exe"`
   For other assistants, click **Copy the connection settings** on the same page.
3. Restart the assistant.
4. Open a map in the editor and ask for something.

## Things to ask

- "Make the red trim in this room teal."
- "Warm up all the lights in the main room."
- "Swap these crates for my barrel model."
- "Make rounds last five minutes."
- "Fix the problems in this map."
- "Show me what you would change before you do it."

Say what you want, not how to do it.

## You stay in charge

- Each change is one step. Ctrl+Z takes it back.
- The editor asks you before the assistant opens or makes a map, plays or exports into your game, installs or removes EVR-Runtime, saves or
  deletes one of your own pieces, or touches a Quest headset.
- The **Assistant** window can stay open beside the map. It lists each change, and **Undo the assistant's last change**
  takes back the newest one.
- **Disconnect all** in that window stops it at once.
- You can keep building while it works.

## What it can't do yet

- Save your map. What it does is in Undo until you save.
- Accept Google's terms for the tools that copy files to a headset.
- Set start options for the game other than `-noovr`, `-windowed` and `-capturevp2`. You type those in Settings.
- Anything that the editor itself can't do. See [Known limits](limits.md).

## What can go wrong

- **It sees no tools.** Restart the assistant. It looks for them only when it starts.
- **It says no map is open.** Open one in the editor first.
- **Claude Code says the settings are invalid.** Use the command above instead of pasting the settings.
