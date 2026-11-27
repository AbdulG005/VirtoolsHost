# VirtoolsHost
Standalone Virtools 3DVIA Player for Windows. Drag, drop, play – no browser needed. And works on Linux/Wine too. But it might need all the GStreamer plugins.

## Usage

1. Install the 3DLifePlayerFULL.msi file, it is needed because it needs the ActiveX control to work at all.
2. Launch the program.
3. Drag a `.vmo, .cmo or .nmo` file onto the window, or use **File → Open**.
4. Press **F11** to toggle full‑screen.

## Settings

Controls = the clsid of the player, not recommended to change.

UseFileUrl=0

1 = pass a file:/// URL instead of a plain Windows path (try this if the control ignores paths)

HtmlMode=1

1 = hosts Shell.Explorer and loads a generated <object> page (same way the browser plugin received its parameters). Use this if direct mode loads nothing. Needed to load the files.

ExtraParams=

Extra raw <param .../> tags for HtmlMode, e.g. <param name='something' value='1'>

ServerRoot=

HtmlMode now serves the game over a built-in local HTTP server (127.0.0.1) so relative asset paths work. By default the folder of the opened file is the web root. If the game references assets in a parent folder (../something), set ServerRoot to that parent folder; files opened from inside it are then served with their sub-path preserved.

UseServer=1

1 = HtmlMode serves the game over the built-in local HTTP server (asset folders work).
0 = old behaviour: generated page in %TEMP% (loads the main file, but relative assets may fail).


ServerHost=127.0.0.1

Host name in the URL. If the player or IE blocks the page, try: ServerHost=localhost

Debug=0

1 = write VirtoolsHost.log next to the exe (requests, 404s, URL navigated to).

UseServer=0 only: 1 = write the generated page into the game's folder (so relative asset paths line up and the page stays a local file://, which Wine/IE allow to run ActiveX). 0 = use %TEMP%.

PageBesideFile=1

## False Positives 
There might be a false positives because it uses ActiveX, but it can be ignored.

## License

MIT
