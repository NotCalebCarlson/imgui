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