# Native MCP for Bambu Studio

This branch prepares editable local Bambu Studio projects with installed H3C presets. The server runs inside the editor and is off by default. The listener uses authenticated, stateless Streamable HTTP on IPv4 loopback.

## Source and license

- Bambu Studio base is [v02.09.01.70](https://github.com/bambulab/BambuStudio/tree/56a57d00a591360cf41bf21383915ee5bf357be5), commit `56a57d00a591360cf41bf21383915ee5bf357be5`.
- OrcaSlicer source is [main at `e44bb4f5bd7c10ac84a9a674c7877335fe8c2314`](https://github.com/OrcaSlicer/OrcaSlicer/tree/e44bb4f5bd7c10ac84a9a674c7877335fe8c2314/src/slic3r/GUI/Mcp), verified December 10, 2026. The [initial native server commit](https://github.com/OrcaSlicer/OrcaSlicer/commit/dc522e59e4ebfe98cd3ca30cc8a8007fb02cedc8) is `dc522e59e4ebfe98cd3ca30cc8a8007fb02cedc8`. The `feature/mcp` branch was absent from the advertised refs. The `v2.5.0` and `v2.5.3` trees contain the earlier Design-tab MCP control, while the general project and slicing server is present on `main`. [OrcaSlicer releases](https://github.com/OrcaSlicer/OrcaSlicer/releases)
- The two pinned license files are identical GNU Affero General Public License version 3 texts. The original Bambu Studio license and upstream notices remain in place. Files adapted from the OrcaSlicer contributors carry source and license attribution. [Bambu Studio LICENSE](../LICENSE), [OrcaSlicer LICENSE.txt](https://github.com/OrcaSlicer/OrcaSlicer/blob/e44bb4f5bd7c10ac84a9a674c7877335fe8c2314/LICENSE.txt)

`McpHttpServer` reuses OrcaSlicer's Boost.Asio/Beast transport, access checks, and connection limits. `McpProtocol` adapts its JSON-RPC framing and tool discovery without the Orca automation catalog. Bambu's `McpLocalServer` owns the listener and hands off one project call at a time with wxWidgets `CallAfter`. The project, preset, and plate handlers corresponding to Orca's `ProjectTools.cpp`, `PresetTools.cpp`, and `PlateTools.cpp` use Bambu Studio's Plater, Sidebar, preset tabs, and background slicer.

## Build on macOS

Use the [upstream macOS compiler prerequisites](https://github.com/bambulab/BambuStudio/wiki/Mac-Compile-Guide), including Xcode with its license accepted if Xcode is selected, and Ninja. Use CMake 3.31, as pinned by the upstream macOS dependency workflow. From the checkout:

```sh
git switch codex/bambu-native-mcp
export CMAKE_BUILD_PARALLEL_LEVEL=6
bash BuildMac.sh -d -x -t 12.0
bash BuildMac.sh -s -x -t 12.0
```

The executable is under `build/$(uname -m)/BambuStudio/BambuStudio.app/Contents/MacOS/BambuStudio`. The dependency build has a Boost 1.84 `source_group` incompatibility with CMake 4.5. If it occurs, change `include/boost/locale` to `include/boost` in the first header `source_group(TREE ...)` of the downloaded Boost `libs/locale/CMakeLists.txt`, or use the CMake version from the upstream build environment.

## Launch and connect Codex

Use a separate Bambu Studio data directory for the fork. In its first-run wizard, install the H3C nozzle variants and filaments you plan to use, then open the Prepare workspace. Start Codex with the bearer token in the environment.

```sh
mkdir -p "$PWD/build/mcp-profile"
export BAMBU_STUDIO_MCP_TOKEN="$(openssl rand -hex 32)"
BAMBU_STUDIO_MCP=1 \
  "./build/$(uname -m)/BambuStudio/BambuStudio.app/Contents/MacOS/BambuStudio" \
  --datadir "$PWD/build/mcp-profile" &
codex mcp add bambu-studio --url http://127.0.0.1:13619/mcp \
  --bearer-token-env-var BAMBU_STUDIO_MCP_TOKEN
codex mcp get bambu-studio
codex
```

To reuse the Codex registration, supply the same token to both processes each time. If the port is in use, set `BAMBU_STUDIO_MCP_PORT` on the app's launch command and use the same port in the Codex URL. For a desktop Codex session that does not inherit shell variables, configure `http_headers = { Authorization = "Bearer YOUR_TOKEN" }` in the `[mcp_servers.bambu-studio]` section in place of `bearer_token_env_var`. This follows OrcaSlicer's direct HTTP client setup. [OrcaSlicer MCP client setup](https://github.com/OrcaSlicer/orcaslicer-mcp-skills)

## Prepare and verify an editable project

1. Call `project_open` with the absolute path of an editable Bambu `.3mf`, or `project_import` with the absolute path of an STL. Save existing work before opening another project. Bambu Studio can show its normal file-load dialogs.
2. Call `plate_inspect` to find exact installed H3C machine names, then pass `machine` to list compatible process presets. Pass `machine` and `process` to narrow the filament list. Inspect also reports the active plate, its object positions, and current selections.
3. Call `presets_select` with `machine`, `process`, and a `filaments` array in existing slot order. A name such as `Bambu Lab H3C 0.4 nozzle` selects that exact nozzle preset. This first pass supports single-diameter mode and ordinary filament slots. Resolve modified presets in the GUI before switching. Missing and incompatible names are checked before applying the requested change.
4. Call `plate_slice` and poll `plate_statistics` until `status` is `sliced`. The result gives available normal-mode time and material estimates. A `no_valid_slice` status after processing means the GUI did not produce a current estimate. Check the active plate in Bambu Studio for validation messages. The tool requires a process without post-processing scripts.
5. Call `project_save` with a new absolute `.3mf` path on a filesystem that supports hard links. It saves all plates using Bambu Studio's editable project export. It saves a copy, so the open document keeps its current name.
6. In stock Bambu Studio with the same H3C presets installed, open the copy. Compare plate count, object assignments and positions, and machine, nozzle, process, and filament selections. Move an object in Prepare and undo the edit to confirm the model remains editable.
