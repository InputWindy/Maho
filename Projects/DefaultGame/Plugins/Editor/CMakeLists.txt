# Editor-only plugin suite (`TYPE Editor`).
#
# M1 of the AI-Native MCP route deleted the five heavy ImGui editor panel plugins
# (`EditorCore` / `EditorViewport` / `EditorInspector` / `EditorConsole` / `EditorPlugins`) and the
# `Samples/EditorApp` shell that hosted them: an agent drives the engine through a lightweight
# `MahoAgentHost.exe` instead, and the declarative game UI (`UIFeature`) is now a single-context
# renderer with no docking / menu-bar / editor-host code in it at all.
#
# What remains here is exactly ONE plugin: the DCC importer. It is `TYPE Editor`, so `maho_add_plugin`
# emits a `[Maho] Skipping Editor-only plugin` line and creates NO target at all in a
# `MAHO_TARGET_TYPE=Runtime` configure -- which is what makes "a runtime output directory contains no
# `Assimp*` artefact" a build-system property instead of a checklist.
#
# The next MCP step (M2) appends `MahoMCP` right here.
add_subdirectory(AssimpImporter)

# `MahoMCP.dll` (M2 of the AI-Native MCP route): the zero-third-party standard MCP server. It is
# `TYPE Editor` like the importer above, so a `Runtime` configure creates neither target and
# `build/runtime/bin` stays free of `*MCP*` / `*Assimp*` artefacts by construction.
#
# Configured AFTER `AssimpImporter` on purpose: `asset.import_dcc` / `asset.import_image` name the
# importer's header-only `AssimpImporter.Interfaces` target, which must already exist.
add_subdirectory(MahoMCP)