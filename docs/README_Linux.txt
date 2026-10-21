Instant Meshes for Linux (x86_64)
=================================

Contents
--------
  InstantMeshes                      the application: interface and command line
  InstantMeshes_Documentation.pdf    the documentation (written for Windows: on
                                     Linux the program is "InstantMeshes", no ".exe")
  LICENSE.txt, LICENSE_xatlas.txt, OFL_Poppins.txt   licenses

Requirements
------------
A 64-bit Linux with glibc 2.35 or later, OpenGL 3.3 and an X11 display
(Wayland desktops run it through XWayland; on Windows, WSL2 with WSLg works).
Tested on Rocky Linux 9 and Ubuntu 22.04. Other distributions of the same age
or newer should work (RHEL / Alma 9, Ubuntu 22.04+, Debian 12+, Fedora 36+).

The file dialog (File > Open, Export mesh, ...) uses the "zenity" program,
which must be installed. The other libraries are present on most desktops;
install them if the program reports a missing library:

  Rocky / RHEL / Alma 9:
    sudo dnf install zenity mesa-libGL libX11 libXrandr libXinerama libXcursor libXi libXxf86vm

  Ubuntu / Debian:
    sudo apt install zenity libgl1 libx11-6 libxrandr2 libxinerama1 libxcursor1 libxi6 libxxf86vm1

Running
-------
  tar xzf InstantMeshes_2.5.0_Linux64.tar.gz
  cd InstantMeshes_2.5.0_Linux64
  ./InstantMeshes                                   the interface
  ./InstantMeshes scene.abc -o scene_retopo.abc -f 75%   the command line
  ./InstantMeshes --help                            all the options

If the window does not open (OpenGL error), try software rendering:
  LIBGL_ALWAYS_SOFTWARE=1 ./InstantMeshes

Differences with Windows
------------------------
- Preferences and recent files are kept in ~/.instantmeshes_*.
- File > Open .imd files with Instant Meshes (--register-imd) is Windows only:
  on Linux, file associations are set by the desktop environment.
- Put quotes around the wildcards of -m ("Mesh*=75%"), or the shell
  expands them.
- File names are case sensitive (the file dialog lists both .obj and .OBJ).

Compiling from source: see "Compiler et lancer (Linux)" in the README of
https://github.com/MattRM2/instant-meshes (script build_linux.sh).
