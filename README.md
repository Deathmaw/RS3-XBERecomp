# Tom Clancy's Rainbow Six 3 and Rainbow Six 3: Black Arrow - XBE Recomp

**This fork adds experimental System Link for Black Arrow.** See [installation and LAN testing](SYSTEM_LINK.md) for the patch for [PepperBelly01's v0.9 release](https://github.com/PepperBelly01/RS3-XBERecomp/releases/tag/v0.9).

An unofficial native PC port of the original Xbox versions of Tom Clancy's Rainbow Six 3 and Rainbow Six 3: Black Arrow. Both games are started from one launcher and share their settings.

This port was created using the [Xbox XBE Recomp](https://github.com/TGP482/XboxXBE-Recomp) tool.

> [!NOTE]
> This project does not include any game assets. You must provide the files from your own legally acquired copies of the games to install or build.

## Installation

- Put your game files in the `assets` folder: a disc image (.iso) of each game, or each game's extracted data files in a folder of its own. You can add one game or both.
- Run `RS3Launcher.exe` and pick a game. The first start of each game compiles its code for your PC, this only happens once.
- Recomp settings can be adjusted in the game's own menu (**Options > Recomp Settings**, below Xbox Live) or in the Settings overlay, opened with <kbd>F10</kbd> at any time. Both games share them, saved in `settings.toml` beside the launcher. Key bindings are set in the overlay.
- Found a bug? Open the Settings overlay (<kbd>F10</kbd>) and click **Bug Report**: it puts a zip with the game's logs, settings and newest crash dump on your Desktop (your Windows user name is taken out of the logs) and opens the project's GitHub issue page. Attach the zip there and say what happened. After a crash, the game offers to make the report itself.
- **Quit Game** in the Settings overlay closes the game (click it twice to confirm).

## Features

Both games have the same features unless one is named.

### Display
- **Display Mode** - Switch between Fullscreen, Borderless and Windowed.
- **Resolution** - Lists every mode your monitor reports, replacing the original 640x480.
- **Render Resolution** - Renders the game at a percentage of the output resolution, for supersampling or downscaling.
- **Aspect Ratio** - 4:3 as on the Xbox, or 16:9, 16:10, 21:9 and 32:9, which show more to the sides and spread the HUD out, while the menus and briefings stay 4:3 in the middle. A shape other than the monitor's is shown with black bars.
- **HUD Width** - On an ultrawide picture, the HUD's side pieces sit at the screen's edges, or within 16:9 in the middle.
- **Team Panel** - On a wide picture, the team panel sits in the middle, or joined to your own panel as on the original screen.
- **16:9 Scopes** - On a wide picture the sniper scope is remade to be round instead of stretched, made from your own game's texture the first time it is seen.
- **Field of View** - Sets the horizontal field of view in play.
- **Max Frame Rate** - Play beyond the Xbox's 30 FPS, up to your monitor's refresh rate or unlimited.
- **V-Sync** - Reduces screen tearing.
- **HDR Output** - HDR10 on displays with Windows HDR on.
- **FPS Counter** - Displays the frame rate on screen.
- **Hide HUD** - Hides the HUD in play, for screenshots. <kbd>H</kbd> (Toggle HUD, rebindable) switches it in play.

### Graphics
- **Multisample Antialiasing (MSAA)** - 2x, 4x or 8x MSAA smooths the edges of 3D shapes while keeping the image sharp.
- **Subpixel Morphological Antialiasing (SMAA)** - Smooths jagged edges across the whole frame, fences and see-through edges included. Can be combined with MSAA.
- **Anisotropic Filtering** - Forces the selected anisotropic filtering level on all textures.
- **Ambient Occlusion** - Adds soft contact shadows where surfaces meet, SSAO or GTAO, with adjustable strength. It stays under smoke and glass.
- **Footprints, Bullet Holes, Blood and Grenade Marks Kept** - Each kind of mark stays up to 64 times longer than the original before it fades.

### Audio
- **Output** - Automatic, Stereo, 5.1 Surround or Mono.
- **Effects, Ambient, Voice and Music Volume** and **Reverb** - Each kind of sound set on its own.

### General
- **Language** - English, French, German, Italian or Spanish: text, voices and videos.
- **Skip Intros** - Skips the logo movies at start up.
- **Skippable Cutscenes** - A mission's opening cutscene can be skipped.
- **Persistent Bodies** - Keeps the bodies of fallen soldiers on the map instead of clearing them.
- **Pause On Focus Loss** - The game and its sound pause while the window is in the background.

### Mouse and Keyboard
- **Mouse Look** - Raw mouse input that turns the view directly, with separate horizontal and vertical sensitivity and inverted axes.
- **Rebindable Keys** - Two keys or mouse buttons per action. Button prompts in the menus and in play, and the training's controller picture, show the keys you have bound.
- **Movement** - Run (<kbd>Shift</kbd>) and the slowest walk (<kbd>Space</kbd>) beside the normal walk, each as Hold or Toggle. **Walking Speed** Advanced steps your pace with the scroll wheel, as the controller's stick does.
- **Lean** - <kbd>Q</kbd> and <kbd>E</kbd>, as Hold or Toggle, while standing or on the move.
- **Free Look** - Hold <kbd>Alt</kbd> to look around while the weapon stays pointed ahead.
- **Inventory** - The middle mouse button opens the weapon wheel at once and the mouse points at the choice; <kbd>1</kbd> to <kbd>4</kbd> pick a slot straight away. <kbd>R</kbd> only reloads.
- **Fire Mode** - <kbd>B</kbd> switches between single shot and automatic.
- **Command Menu** - Your team's orders work with the mouse and keyboard.
- **Clickable Menus** - The menus, the loadout and the profile name entry work with the mouse and keyboard.
- **Auto-Aim** - The game's own aim help, off by default with the mouse and keyboard (a controller plays as on the Xbox).

### Controller
- Supports Xbox, PlayStation and Switch controllers, with hot plugging and rumble. The controller plays as on the original Xbox.
- **Vibration** and **Inverted Axes** can be set separately from the mouse. Button prompts switch between keys and controller buttons with whichever you last used.

### Split Screen (Black Arrow)
- **Input Devices** - Choose each player's devices in the Controller tab: a controller, the keyboard and mouse, or both.
- The mouse turns only the keyboard player's view, the prompts show keys for the keyboard player and buttons for the other, and the loadout works with the mouse in the keyboard player's half.

### Textures
Set in `settings.toml` (`custom_textures`, `dump_textures`, `texture_dump_format`).
- **Texture Replacement** - Replaces the game's textures with the `.dds` or `.png` images in the `textures\replacement` folder beside the exe.
- **Texture Dumping** - Saves every texture the game uses into the `textures\dumps` folder beside the exe, as PNG or DDS.

### Miscellaneous
- **Launcher** - `RS3Launcher.exe` starts either game and remembers the last one picked.
- **In-Game Settings** - The recomp settings in the game's own Options menu: Options > Recomp Settings, a Section row picking Display, Picture, Graphics, More Graphics, Audio, General, Mouse, Movement or Controller, each value chosen from the game's own list, with a controller or the keyboard and mouse.

## Known Issues

- The first time something new is drawn, its shaders are made for your graphics card: a brief hitch the first time you play an area. They are kept, so it happens once.
- On a wide picture, the sniper scope may show its stretched 4:3 look the first time it is used, while its round version is made.

## System Requirements

### Minimum
- **OS**
  - Windows 10 64-bit
- **GPU** with support for Direct3D 12

## Credits

- [Xbox XBE Recomp](https://github.com/TGP482/XboxXBE-Recomp), the recompiler and runtime this is built on.
- [XenonRecomp](https://github.com/hedge-dev/XenonRecomp) for the overridable function layout and instruction hooks.
- [Zydis](https://github.com/zyantific/zydis) for decoding x86 instructions, [toml++](https://github.com/marzer/tomlplusplus) for the configs, [Dear ImGui](https://github.com/ocornut/imgui) for the settings overlay and [SDL](https://github.com/libsdl-org/SDL) for the window, input and controllers.
