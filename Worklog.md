# November 16

5 hours today <br>
5 hours total

Github commits ```fe241e2``` to ```62f425b```: <br>
[See code after this day on GitHub](https://github.com/NotCalebCarlson/imgui/tree/62f425baad71f2583ae2d14f45d900bed9b3e5af)

* Used AI to generate a starter project using Dear ImGui.
* Configured project to target both Windows and Linux using GLFW and OpenGL.
* Decided to drop multi-platform support in favor of a minimal DirectX11 build.
* Added support for wine (wine is not an emulator) for testing on Linux.
* Began creating the UI for the program using Dear ImGui.

# November 17

4 hours today <br>
9 hours total

Github commits ```9556772``` to ```2d1d5f6```:<br>
[See code after this day on GitHub](https://github.com/NotCalebCarlson/imgui/tree/2d1d5f60ddaa2cad9708ed72f34bc8c216f12469)

* Refined UI layout to display hardware specs of the computer.
* Added an embedded 'Roboto' font to the application.
* Began roughing out support for multi-threaded operations. <br>
(Keeping the UI responsive as updates and other tasks are being executed.)

# November 19

2 hours today <br>
11 hours total

Github commits ```cbbfeb0``` to ```1ae3f0f``` <br>
[See code after this day on GitHub](https://github.com/NotCalebCarlson/imgui/tree/1ae3f0fb2955c3e4be55b12518fe006d8a5f6ef7)

* Created a SafeThread class to support safer and easier thread managment.
* The SafeTrhead class utilizes both mutex locks and std::atomic<> variables to avoid race conditions.

# November 29

5 hours today <br>
16 hours total

Github commits ```b5564a6``` to ```a050ecd``` <br>
[See code after this day on GitHub](https://github.com/NotCalebCarlson/imgui/tree/a050ecd1e0a70e5ff0de154ca51ea91dedf354ea)

* Added git submodule 'hwinfo' for detecting the hardware configuration of the host.
* Added cmake generation of 'pci.ids.h'
* Switched from a make using MinGW and GCC to Zig (cmake is still used to generate 'pci.ids.h')
* Created a 'Counter' class to report the runtime of child-threads.

# November 30

1 hour today <br>
17 hours total

Github commits ```baf13fc``` to ```284c66a``` <br>
[See code after this day on GitHub](https://github.com/NotCalebCarlson/imgui/tree/284c66ac2d18e3caa1cc8d5f44533194b9ab1831)

* Added an application log to the GUI.
* Implemented detection of CPU model and computer model.
* Switched GUI color theme to a dark theme.
* Fixed gitignore to prevent unneccesary file tracking in '.cache/' and '.zig-cache/'

# December 1

3 hours today <br>
20 hours total

Github commits ```64920ed``` to ```d2c28b4```: <br>
[See code after this day on GitHub](https://github.com/NotCalebCarlson/imgui/tree/d2c28b4b0f610018bddbeab419d32eda6b5a750d)

* Explicitly configured `clangd` for editor hover hints and fixed relative paths in `compile_commands.json`.
* Adjusted hardware table sizing flags (`SizingFixedFit`).
* Implemented system memory detection (module count and total capacity).

# December 2

4 hours today <br>
24 hours total

Github commits ```338db8e``` to ```ed230c0```: <br>
[See code after this day on GitHub](https://github.com/NotCalebCarlson/imgui/tree/ed230c02b2a769543961b2327f3dd2ea77b76e39)

* Implemented storage drive, Wi-Fi adapter, and Bluetooth radio detection.
* Built automatic Windows Update search, download, EULA caching, and installation using the Windows Update COM API (`WUAPI`).

# December 4

3 hours today <br>
27 hours total

Github commits ```59e1ffb``` to ```b432178```: <br>
[See code after this day on GitHub](https://github.com/NotCalebCarlson/imgui/tree/b43217853a62e5c0c960da3de5a8104455554f5b)

* Refined UI layout, scaling, and dark theme styling.
* Added automatic reboot and resume across restarts using `AutoAdminLogon`, LSA private data password storage, automatic account detection, and an elevated `ONLOGON` Scheduled Task.
* Added the `--mdt` CLI flag and enabled optional driver update detection (`BrowseOnly=1`).
* Added Windows activation status checking and automatic activation support.

# December 7

0.5 hours today <br>
27.5 hours total

Github commit ```cb84ecd```: <br>
[See code after this day on GitHub](https://github.com/NotCalebCarlson/imgui/tree/cb84ecd874f8248624946ec55af0519339c9a432)

* Added MDT deployment helper scripts (`CopyForce.bat` and `Cleanup.bat`).

# December 9

3 hours today <br>
30.5 hours total

Github commits ```4b16806``` to ```cb3830e```: <br>
[See code after this day on GitHub](https://github.com/NotCalebCarlson/imgui/tree/cb3830e459429fd866d7d3377454751bd01f3834)

* Enabled automatic update checking on startup alongside hardware spec detection.
* Improved window resize responsiveness, moved the Activity Log into a header button and modal popup, and added per-update download/install statuses (including `"Installed"`).
* Added live System Network Download and CPU sparklines (`SystemActivityMonitor`) as a visual sign of life.
* Added cancellable retries for post-reboot update checks, downloads, and failed update installations, plus a 5-second `LogonTrigger` delay.
* Added persistent, crash-safe file logging (`%ProgramData%\DriverInstaller\app.log`) and top-level exception capture.
* Added Direct3D 11 device-loss recovery (`DXGI_ERROR_DEVICE_REMOVED`/`RESET`) and `DXGI_STATUS_OCCLUDED` throttling, and moved log I/O out of `SafeThread` locks.