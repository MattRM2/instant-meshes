# Instant Meshes (MattRM2 fork)

<img width="170" height="166" src="resources/icon.png">

Fork of [wjakob/instant-meshes](https://github.com/wjakob/instant-meshes) for VFX
pipelines: the Instant Meshes quad remesher, with native Alembic and USD reading
and writing, per-mesh remeshing (command line and Outliner), percentage targets,
UVs, USD proxies and a dark "Matt Dark" interface. Windows and Linux.

![Instant Meshes 2.5: the Matt Dark interface and the Outliner](docs/cover.png)

## Download

Releases are on the [releases page](https://github.com/MattRM2/instant-meshes/releases):

| System | File | Run |
|---|---|---|
| Windows 10 / 11 (64-bit) | `InstantMeshes_<version>_Win64.zip` | unzip anywhere, run `InstantMeshes.exe` |
| Linux x86_64 (glibc 2.35+) | `InstantMeshes_<version>_Linux64.tar.gz` | `tar xzf`, then `./InstantMeshes` (install `zenity`, see below) |

Each archive holds the executable, the PDF documentation and the licenses. Nothing
to install on Windows. **There is no macOS build**: the code inherited from the
original project still has its macOS configuration, but I have neither compiled nor
tested it.

## Based on

This repository is based on the interactive meshing software developed for the
publication

> **Instant Field-Aligned Meshes**<br/>
> Wenzel Jakob, Marco Tarini, Daniele Panozzo, Olga Sorkine-Hornung<br/>
> In *ACM Transactions on Graphics (Proceedings of SIGGRAPH Asia 2015)*<br/>
> [PDF](http://igl.ethz.ch/projects/instant-meshes/instant-meshes-SA-2015-jakob-et-al.pdf),
> [Video](https://www.youtube.com/watch?v=U6wtw6W4x3I),
> [Project page](http://igl.ethz.ch/projects/instant-meshes/)

## What this fork does: native Alembic (.abc) and USD

This fork reads and writes Alembic files with **no dependency at all** (no Alembic
library, no Imath): the Ogawa format, polygon meshes, transforms, instances and the
hash chain (MurmurHash3 / SpookyHash) are implemented in `src/ogawa.*` and
`src/abc*.cpp`. Polygon geometry only, no animation (an animated file is read at its
first frame).

USD (`.usd`, `.usda`, `.usdc`, `.usdz`) is read and written the same way, **without
the USD library** (`src/usd*.cpp`): text, Crate binary (versions 0.2 to 0.13,
compressed or not) and usdz packages, checked value by value against Pixar's
library. On the 2,440 test files of OpenUSD itself (every corner of the format,
Crate 0.0.1 to 0.11): 2,214 layers read as Pixar reads them, 1,731 of its 1,740
composed meshes identical, and no file crashes or hangs the reader
(`tests/check_openusd_corpus.py`).

### Using the interface

Start the program with no argument. **File > Open** (or a file dropped on the
window) opens a scene (`.abc`, `.obj`, `.usd*`), an `.imd` project or a mesh. The
usual flow: choose the target (**Target**, in faces or as a % of the input
polygons), solve the orientation field (first **Solve** button), then the position
field (second **Solve**); **Export mesh** is then enabled. The interface elements
show a tooltip after a second of hovering, and the **Advanced** panel shows details
about the input mesh, the fields and the result. Navigation (orbit, pan, zoom) is
chosen in File > Preferences (table below). The brush tools, the first button of
each **Tool** row, edit the fields by hand.

### Command line

```
InstantMeshes.exe scene.abc -o scene_retopo.abc -f 75%
```

| Option | Effect |
|---|---|
| `-o file.abc` | Alembic output (also `.obj` / `.ply` / `.usda` / `.usdc` / `.usdz`); can be the input file (atomic replacement) |
| `-f 75%` | Target as a percentage of the original polygons (as shown in Blender); `-f 5000` = number of faces |
| `--list` | Lists the meshes of an `.abc` (path, faces, vertices, animated / instanced) or the objects of an `.obj` or a USD file |
| `-m <name>=<target>` | Remeshes the named meshes separately and puts them back into a copy of the file (`.abc` or `.obj`), or into a `.usda` / `.usdc` layer placed over a USD file |
| `--proxy` | USD: keeps the meshes and adds their remeshed copy as a **proxy** (purpose `proxy`, `proxyPrim` on the original switched to `render`, the original's material, UVs transferred by default) in a proxy layer `<output>_proxy.usda` / `.usdc`, **referenced by the scene** |
| `--others <target>` | Also remeshes all the other meshes; without this option they are copied unchanged |
| `--sort asc\|desc`, `--top <n>` | With `--list`: sorts by face count, ascending / descending, and keeps only the first n (`--sort desc --top 10` = the 10 heaviest objects) |
| `--dry-run` | Prints the plan of `-m` / `--others` without computing or writing anything |
| `--uv transfer` | Transfers all the UV maps of the original onto the remeshed mesh, island by island (no face stretched over a seam), in whole-file mode as in per-mesh mode; `.obj`, `.abc` or USD output (`--uv none` by default) |
| `--uv unwrap` | New UVs for the remeshed mesh (xatlas, built in): islands flattened with little distortion and packed in the [0, 1] square, polygons never cut, no mirrored or overlapping island; one `UVMap` map |
| `--keep-shape` | Shape first: a result that lost thin parts (tubes, wires, panels) is redone denser, up to 5 tries; in per-mesh mode, a mesh that needs all its faces is kept as is. Slower, hence the option |
| `--keep-border` | Puts the remeshed free border back exactly on the original border (corners and curves included): objects that touch, like floor tiles, stay joined after a separate remesh. Implies `-b`; `.obj`, `.abc` or USD output |
| `--progress` | Prints a conspicuous progress block (3 lines) before the first mesh and after each processed mesh: percentage weighted by input faces, bar, meshes done / total, elapsed and estimated remaining time |
| `--skip-failed` | A mesh that cannot be remeshed (e.g. no face for a target that is too small) is copied unchanged instead of stopping everything; the list of skipped meshes is printed at the end |

Example, per object:

```
InstantMeshes.exe scene.abc -o scene_retopo.abc -m "MeshA=75%" -m "MeshB=85%" --others 25%
```

- `<name>`: an object name (`MeshA`) or a path from the root (`Props/MeshA`, the
  leading `/` is optional). Wildcards `*` and `?` (`"Mesh*=75%"`,
  `"Props/*=60%"`); case sensitive. A parent designates every mesh below it.
- If several `-m` designate the same mesh, **the last one wins**: write the general
  case first, the exceptions after.
- `<target>`: `75%` (of this mesh's polygons) or `5000` faces.
- Everything is checked before the first computation (rule without a match,
  animated or instanced object, output that is not `.abc`). If a mesh fails,
  nothing is written.
- Put the wildcards in quotes (under Git Bash or Linux, the shell would expand
  them).

For a remeshed mesh: name, parent transform and user properties are kept; UVs,
normals and per-vertex / per-face attributes are removed (they no longer match the
topology); a single material (face set) is rebuilt on all the faces, several
materials are removed. The rest of the file (other objects, cameras, curves,
animations, metadata) is copied block by block.

OBJ scenes: the same per-object mode (`-m`, `--others`, `--list`, `--dry-run`),
`.obj` output. Objects are the `o` blocks, or the `g` groups without `o`. Objects
that are not targeted keep their lines as they are (positions, UVs, normals,
materials), only their face indices are renumbered; a remeshed object keeps its
most used material (an OBJ cannot leave an object without a material).

USD scenes: the same per-object mode, but the output is a light **layer** (`.usda`
or `.usdc`) that loads the original as a sublayer (`subLayers`) and only overrides
(`over`) the remeshed meshes; the original file is never modified. Open the layer
in Blender, Houdini, Maya or usdview.

```
InstantMeshes.exe asset.usdc -o asset_retopo.usda -m "Hero*=50%" --uv transfer
```

- Read: the defined (`def`) `Mesh` prims of the file, placed by `xformOpOrder`
  (all the operations, `!invert!`, `!resetXformStack!`), first frame if animated,
  UVs as `texCoord2f` primvars (or `st` / `uv`).
- Written for a remeshed mesh: points (in mesh space), faces, `extent`, UVs with
  `--uv`; normals, non-constant primvars, creases and holes blocked (`= None`);
  `GeomSubset`s deactivated and the mesh bound to their most used material. Scene
  metadata copied.
- The file is **composed** the way USD does it: sublayers, references, payloads,
  selected variants, inherits, specializes. A mesh coming from a reference can be
  remeshed or get a proxy; referenced files are never modified. Not composed: time
  offsets, relocates, value clips.
- Binary outputs: `.usdc` (Crate 0.8.0) and `.usdz` (package), about 2.5 times
  lighter than text; Pixar's compliance checker finds no error in them. A layer
  placed over a scene is `.usda` or `.usdc` (a `.usdz` would have to contain the
  scene).

USD proxies (`--proxy`): the meshes targeted by `-m` / `--others` are kept, their
remeshed copy is added as a proxy (what viewports show, while the render keeps the
original). The proxies go in a **separate layer**, and the **scene references it**
(as in production): you keep opening the scene, which brings its proxies. Three
passes give three proxy layers, all referenced by the same scene.

```
# -o names the scene: it is modified in place
InstantMeshes.exe asset.usdc -o asset.usdc --proxy --others 5%
# another name: a copy of the scene, like a "Save as"
InstantMeshes.exe asset.usdc -o asset_v2.usdc --proxy -m "Hero=10%" --others 3%
```

- In place, the **only change** to the scene is the reference
  (`prepend references = @./asset_proxy.usdc@</Asset>` on the root prim): in a
  `.usdc` the new data is appended at the end and every other byte stays in place;
  in a `.usda` the reference is written into the text, the rest untouched. A copy
  keeps the scene's format (`.usda`, `.usdc` or `.usd`).
- A **`.usdz` stays a package**: its root layer receives the reference, the proxy
  layer goes **inside** (`asset_proxy.usdc`, next to the root layer), and its other
  files (sublayers, textures) are kept as they are. In place or as a copy (`-o`
  another `.usdz`); Pixar's compliance checker finds no error. The layers of a
  package are read in place (`scene.usdz[parts/asset.usdc]`).
- The proxy layer is `<output>_proxy`, next to the output, in its format
  (`asset_proxy.usdc`). It holds the proxies and what the meshes gain (purpose,
  `proxyPrim`), and loads nothing itself. A second pass writes `asset_proxy2.usdc`,
  referenced as well.
- The proxy takes the original's material. A material outside the root prim
  (`/materials`, as Solaris writes it) goes through a relay,
  `/World/proxy_materials/<name>`, that **references** it: same network, same
  textures, its changes followed.
- `geo/render` convention: `/Asset/geo/render/Body` gets `/Asset/geo/proxy/Body`,
  same hierarchy, transforms copied (animation included). Never under the `render`
  scope, which Blender ignores as a whole when importing proxies.
- Otherwise: a `<name>_proxy` sibling with the mesh's transform.
- `proxy` / `guide` meshes get none; a proxy that already exists is an error,
  detected before any computation (to redo it, remove its reference). A mesh at the
  root (`/Hero`) gets none: it must be under a root prim (`/World/Hero`).
  `--dry-run` shows where each proxy will go and the layer that holds them.
- Blender imports render meshes by default: tick **Proxy** in the USD import
  options to see the proxies.

From an OBJ to a USD asset with its proxy, in two commands: a conversion to the
same polygon count (100%: remeshed, about as many faces) with new UVs, then a 10%
proxy that takes those UVs. The first command merges all the objects of the OBJ
into a single mesh.

```
InstantMeshes.exe model.obj -o model.usda -f 100% --uv unwrap
InstantMeshes.exe model.usda -o model.usda --proxy --others 10%
```

Instances: in per-mesh mode, an instanced geometry is **a single entry**
(`--list`: `(instanced x250)`), remeshed **only once**, and all its instances show
the result; the instancing is kept. `-m` accepts any of its appearances.

- **Alembic**: the geometry is replaced on the source object, which all the
  instances (`.instanceSource`) pick up.
- **USD, PointInstancer**: the prototype's mesh is replaced in place.
- **USD, `instanceable` prims**: USD ignores any change under an instance; the new
  mesh goes in a **class** (`_IM_...`) that each instance **inherits**
  (`inherits`), the referenced file is not touched. Instances still share a single
  prototype.
- **Variants**: other selections = other prototypes, listed separately; with
  identical geometry (material variants), remeshed once.
- `--proxy`: the proxy goes in the prototype, every instance has it.
- **Nested instances** (USD): listed, not remeshed.
- **Whole-file mode** (`-f`, `-s`, `-v` without `-m`): a single mesh, so no
  instancing is possible. In Alembic, each instance is placed and merged; in USD,
  instanced meshes are **ignored** (a warning counts them). To keep the instancing:
  per-mesh mode.

Memory, in per-mesh mode: one mesh is remeshed at a time (about 800 bytes per input
vertex), so the peak is that of the largest remeshed object, not of the scene. An
Alembic is read on demand; an OBJ is read once and kept in memory at about 3 times
its size. Remeshed meshes wait for the final write in a temporary file next to the
output (`.spool.tmp`, deleted at the end). An object whose input has to be
subdivided before remeshing (the most expensive case) is flagged in the log.

Accuracy of `-f N%`: about ±3% on real meshes, less accurate below a few hundred
polygons.

**Shape first (`--keep-shape`, off by default because it is slower)**: after each
remesh, the original surface is compared with the result. If it lost parts (tubes,
wires, frames, panels thinner than the edges, whose faces merged), the mesh is
redone with twice as many faces, up to 5 tries, even if that overshoots the target
(the log says so). A mesh that only keeps its shape with as many faces as it has
(low-poly props, thin panels) is **kept as is** and listed at the end of the pass;
no proxy for it. Measured on Pixar's Kitchen Set: 842 proxies out of 859 without a
missing part.

### Interface: Outliner and projects (`.imd`)

- **File menu**: New, Open (scenes `.abc` `.obj` `.usd*`, `.imd` projects, meshes),
  Open recent, Save, Save as, Import legacy state, Export mesh, Write scene,
  Preferences, Quit, with Ctrl+N / O / S / Shift+S / Q. A file dropped on the
  window opens too.
- **UV checker** (Advanced > UV checker): a texture on the UVs of the input (greyed
  out when it has none) and of the result (those of Export mesh > UVs), to compare
  the high and the low; tiling x1 to x16, **Load image...** for another texture, `\`
  switches between the two.
- **3D view**: a **left click** on a mesh selects it in the Outliner (which scrolls
  to its row) and shows it in orange; Shift or Ctrl adds or removes it, a click in
  the void clears the selection. **F** (or numpad `.`) frames the selection.
  **File > Preferences** chooses the navigation, kept from one session to the next:

  | Navigation | Orbit | Pan | Zoom |
  |---|---|---|---|
  | Instant Meshes (default) | left drag | right drag, Shift + left drag | wheel |
  | Maya | Alt + left drag | Alt + middle drag | Alt + right drag, wheel |
  | Blender | middle drag | Shift + middle drag | Ctrl + middle drag, wheel |
- **Outliner** (right): the scene's meshes as a tree. Checkboxes, selection, sort,
  filter (`Rock`, `*Rock*`, `Props/*`). Double click: the mesh opens alone in the
  view. Per mesh: faces, own target (like `-m`, in orange) or default (`--others`),
  state (done, failed, stale). The Scene settings also apply to hand work in the
  view: Keep border (which ticks Align to boundaries) and Deterministic at
  extraction, USD proxies when the scene is written.
- **Process checked** remeshes the checked meshes in the background (progress bar,
  cancel). **Use viewport result** keeps a mesh edited by hand. The banner at the
  top of the view says what it shows: `WHOLE SCENE` (the whole scene, all meshes
  merged) or `MESH: name (alone)`. Extracted from the whole scene, the result is
  split back per mesh (each face goes to the nearest mesh); extracted from a single
  mesh, it stays with that mesh. **Write scene** writes the scene. **Copy command
  line** gives the same command for the farm.
- **`.imd` projects** (File > Save): the scene (referenced, not copied), the
  settings, the target and state of each mesh, the results already computed and the
  strokes made by hand. If the scene moved, the project looks for it next to
  itself, then asks you; if it changed, the modified meshes become "stale".
- **Command line**: `--save-imd job.imd` saves a plan (`-m` / `--others`, with or
  without `--dry-run`); `InstantMeshes.exe job.imd -o scene_retopo.abc` runs it
  (what is already done is not recomputed); `--register-imd` (or File > Open .imd
  files with Instant Meshes) opens `.imd` files on double click, with their icon
  (for your user, no administrator rights).

### Building (Windows)

Double-click `build_windows.bat` (Visual Studio 2022 required; the script uses the
CMake 3.x shipped with Visual Studio, as CMake 4 is incompatible with the bundled
GLFW). It then runs the tests: `im_tests` (unit tests, including fuzzing of the
readers) and `tests/test_cli.py` (command line, if Python is installed). Tools:
`build\Release\abc_dump.exe [--verify] file.abc`, and the Blender scripts in
`tests/`.

### Building and running (Linux)

**Prebuilt version**: `InstantMeshes_<version>_Linux64.tar.gz` on the
[releases page](https://github.com/MattRM2/instant-meshes/releases). It needs a
64-bit Linux with glibc 2.35 or newer (Rocky / RHEL / Alma 9, Ubuntu 22.04+,
Debian 12+, Fedora 36+), OpenGL 3.3 and an X11 display (XWayland under Wayland;
WSL2 with WSLg under Windows). Tested on Rocky Linux 9 and Ubuntu 22.04.

The file dialog uses the **`zenity`** program, which must be installed. The other
libraries are present on most desktops:

```bash
# Rocky / RHEL / Alma 9
sudo dnf install zenity mesa-libGL libX11 libXrandr libXinerama libXcursor libXi libXxf86vm
# Ubuntu / Debian
sudo apt install zenity libgl1 libx11-6 libxrandr2 libxinerama1 libxcursor1 libxi6 libxxf86vm1
```

```bash
tar xzf InstantMeshes_2.5.0_Linux64.tar.gz
cd InstantMeshes_2.5.0_Linux64
./InstantMeshes                                    # the interface
./InstantMeshes scene.abc -o scene_retopo.abc -f 75%
LIBGL_ALWAYS_SOFTWARE=1 ./InstantMeshes            # if the window does not open (OpenGL)
```

**Building**: GCC 11 or newer (including GCC 14 from `gcc-toolset-14`) and
**CMake 3.x** (CMake 4 is incompatible with the bundled GLFW, as on Windows). Build
dependencies:

```bash
# Rocky / RHEL / Alma 9
sudo dnf install gcc-c++ make cmake git rsync python3 \
    libX11-devel libXrandr-devel libXinerama-devel libXcursor-devel libXi-devel mesa-libGL-devel zenity
# Ubuntu / Debian
sudo apt install build-essential cmake git python3 \
    libx11-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev libgl-dev zenity
```

```bash
git clone --recursive https://github.com/MattRM2/instant-meshes
cd instant-meshes
./build_linux.sh            # builds into build-linux/, then runs the tests
./build_linux.sh package    # + dist/InstantMeshes_<version>_Linux64.tar.gz
./build-linux/InstantMeshes
```

The script only prints errors: thousands of warnings come from the bundled
libraries (Eigen) and stay in `build-linux/build.log`. Under WSL, build in the Linux
home folder (`~/`) rather than in `/mnt/c` or `/mnt/e`, which are much slower.
Differences with Windows: settings and recent files live in `~/.instantmeshes_*`,
and the `.imd` file association (`--register-imd`) is Windows only.

## Licenses and credits

- Instant Meshes: BSD license, see `LICENSE.txt` (© Wenzel Jakob, Daniele Panozzo,
  Marco Tarini, Olga Sorkine-Hornung).
- Poppins (interface font): SIL OFL, `resources/fonts/OFL.txt`.
- xatlas (UV unwrapping): MIT, `ext/xatlas/LICENSE`.
- Since version 10.2, Modo uses the Instant Meshes algorithm for its automatic
  retopology
  ([interview](https://www.foundry.com/trends/design-visualisation/mitsuba-renderer-instant-meshes)).
