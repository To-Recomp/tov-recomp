Tales of Vesperia recompilation (Xbox 360, Japan/Korea disc)

The To Recomp Launcher installs and prepares this archive. It asks for two files of yours:
  1. your disc image (.iso), "Tales of Vesperia (Japan, Korea)";
  2. default.pe: the decrypted basefile of that disc's default.xex, made with a third-party tool on your own machine, for
     example `xextool -b default.pe default.xex` (XexTool by xorloser).
Preparing copies the game files (6 GB) and compiles the game on your computer. Nothing is downloaded. Allow 9 GB of disk.
A graphics card and driver with Vulkan 1.3 are required. F1 opens the settings menu, F11 toggles full screen.

By hand:  tov-prepare <disc.iso> <default.pe> --data <folder>   then   tov-start --data <folder>
