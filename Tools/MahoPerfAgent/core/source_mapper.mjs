/// @file
/// @brief Maps a hotspot name (task or RDG pass) onto the REAL source files of this repository.
///
/// WHY A STATIC TABLE PLUS AN OPTIONAL SCAN
///   A trace names a task (`Motion.Integrate`, `Render.SceneClearPass`, `RHI.WaitInFlightFence`) but
///   nothing else; an Agent reading the report has to jump to code. The table below is the curated
///   `prefix -> files + symbols` index (it is the same vocabulary the plan fixed: `Motion.Integrate`,
///   `SceneMirror.*`, `Render.*`, `RHI.*`, `GPUDriven.*`, `UIFeature.*`, `TaskGraph.Wait`,
///   `TaskSystem.AdvanceWait`, `Runtime.OnFrame`, `PostProcess`, `Terrain`, `Foliage`, `Water`,
///   `VolumetricCloud`, `VirtualShadowMap`, `SurfaceCache`, `VoxelSDF`). Because a table rots, every
///   entry is VERIFIED against the file system when `repoRoot` is provided, and a name the table does
///   not know still gets a lightweight filename scan of `Engine/ Plugins/ Projects/ Samples/`.
///
/// ZERO DEPENDENCIES: `node:fs` / `node:path` only.

import fs from 'node:fs';
import path from 'node:path';

/**
 * @brief The curated index: one entry per documented hotspot family.
 *
 * `match` is anchored at the start of the name (a task name is `Category.Thing`), `examples` are the
 * concrete names the engine actually emits today (they double as documentation), `symbols` are the
 * identifiers to grep for once the file is open.
 */
export const SOURCE_MAP = Object.freeze([
  {
    match: /^Motion\./,
    system: 'ECS motion integration',
    examples: ['Motion.Integrate'],
    files: [
      'Samples/AgentHost/Private/Main.cpp',
      'Engine/Core/Public/Core/Task/TaskGraph.h',
      'Engine/Core/Private/Task/TaskGraph.cpp',
    ],
    symbols: ['Motion.Integrate', 'ScheduleParallel', 'FTaskGraph::Submit'],
  },
  {
    match: /^SceneMirror\./,
    system: 'Scene mirror snapshot publication',
    examples: ['SceneMirror.PublishSnapshot'],
    files: [
      'Plugins/World/SceneMirror/Private/SceneMirrorModule.cpp',
      'Plugins/World/SceneMirror/Public/SceneMirror/ISceneMirror.h',
    ],
    symbols: ['SceneMirror.PublishSnapshot', 'AddTask', 'ISceneMirror'],
  },
  {
    match: /^RenderKit\./,
    system: 'RenderKit pass graph',
    examples: ['RenderKit.TransientProbe'],
    files: [
      'Plugins/Rendering/RenderKit/Private/RenderKitModule.cpp',
    ],
    symbols: ['RenderKit.TransientProbe', 'AddClearPass'],
  },
  {
    match: /^Render\./,
    system: 'RDG frame graph',
    examples: ['Render.SceneClearPass', 'Render.SubmitFrame', 'Render.BeginFrameSlot', 'Render.ReadGpuTimings'],
    files: [
      'Plugins/Rendering/RenderKit/Private/RenderKitModule.cpp',
      'Plugins/Rendering/Render/Private/RDGBuilder.cpp',
      'Plugins/Rendering/Render/Private/RenderModule.cpp',
      'Plugins/Rendering/Render/Public/Render/IRender.h',
    ],
    symbols: ['AddClearPass', 'FRDGBuilder', 'FRDGPassGpuTiming', 'PublishGpuTimings'],
  },
  {
    match: /^RHI\./,
    system: 'RHI / Vulkan synchronisation',
    examples: ['RHI.WaitInFlightFence', 'RHI.QueueSubmit', 'RHI.QueuePresent', 'RHI.CaptureTimestamps'],
    files: [
      'Plugins/Rendering/RHI/Private/VulkanRHIModule.cpp',
      'Plugins/Rendering/RHI/Private/VulkanSwapchain.cpp',
      'Plugins/Rendering/RHI/Public/RHI/IRHI.h',
    ],
    symbols: ['vkWaitForFences', 'vkQueueSubmit', 'vkQueuePresentKHR', 'CaptureTimestamps'],
  },
  {
    match: /^GPUDriven\./,
    system: 'GPU-Driven cluster pipeline',
    examples: ['GPUDriven.Upload', 'GPUDriven.Scatter', 'GPUDriven.Cull.0', 'GPUDriven.Draw.0'],
    files: [
      'Plugins/Rendering/GPUDriven/Private/GPUDrivenModule.cpp',
      'Plugins/Rendering/GPUDriven/Public/GPUDriven/IGPUDriven.h',
      'Plugins/Rendering/GPUDriven/Public/GPUDriven/GPUDrivenStreamingBatch.h',
    ],
    symbols: ['FGPUDrivenFrameStats', 'UploadedBytesTotal', 'Scatter', 'Cull'],
  },
  {
    match: /^UIFeature\./,
    system: 'UI feature renderer',
    examples: ['UIFeature.DrawUI'],
    files: [
      'Plugins/UI/UIFeature/Private/UIFeatureModule.cpp',
      'Plugins/UI/UIFeature/Private/UIRenderer.cpp',
    ],
    symbols: ['UIFeature.DrawUI', 'FUIRenderer'],
  },
  {
    match: /^TaskGraph\.Wait$|^TaskGraph\./,
    system: 'TaskGraph retirement wait',
    examples: ['TaskGraph.Wait'],
    files: [
      'Engine/Core/Private/Task/TaskGraph.cpp',
      'Engine/Core/Public/Core/Task/TaskGraph.h',
    ],
    symbols: ['TaskGraph.Wait', 'WaitUntil', 'ETraceSpanCategoryType::Wait'],
  },
  {
    match: /^TaskSystem\.AdvanceWait$|^TaskSystem\./,
    system: 'Frame retirement / worker pool advance',
    examples: ['TaskSystem.AdvanceWait'],
    files: [
      'Engine/Core/Public/Core/Task/TaskSystem.h',
      'Engine/Core/Private/Task/WorkerPool.cpp',
    ],
    symbols: ['TaskSystem.AdvanceWait', 'Advance(', 'GetCurrentParallelSlot'],
  },
  {
    match: /^Runtime\.OnFrame$|^Runtime\./,
    system: 'Engine frame loop',
    examples: ['Runtime.OnFrame'],
    files: [
      'Engine/Runtime/Private/EngineRuntime.cpp',
      'Engine/Runtime/Public/Runtime/EngineRuntime.h',
    ],
    symbols: ['Runtime.OnFrame', 'NotifyFrameBegin', 'NotifyFrameEnd'],
  },
  {
    match: /^(PostProcess|PostFX)\./,
    system: 'post-processing chain',
    examples: ['PostProcess.Bloom', 'PostFX.Tonemap'],
    files: [
      'Plugins/WorldFX/PostProcess/Private/PostProcessModule.cpp',
      'Plugins/WorldFX/PostProcess/Private/PostProcessShaders.h',
    ],
    symbols: ['PostProcess', 'Bloom', 'Tonemap'],
  },
  {
    match: /^Terrain\./,
    system: 'CDLOD terrain',
    examples: ['Terrain.Update', 'Terrain.CdlodSelect'],
    files: [
      'Plugins/WorldFX/Terrain/Private/TerrainModule.cpp',
      'Plugins/WorldFX/Terrain/Private/TerrainCdlod.h',
    ],
    symbols: ['TerrainModule', 'Cdlod'],
  },
  {
    match: /^Foliage\./,
    system: 'foliage instances',
    examples: ['Foliage.Scatter', 'Foliage.Cull'],
    files: [
      'Plugins/WorldFX/Foliage/Private/FoliageModule.cpp',
      'Plugins/WorldFX/Foliage/Private/FoliageMath.h',
    ],
    symbols: ['FoliageModule', 'FoliageMath'],
  },
  {
    match: /^Water\./,
    system: 'water surface',
    examples: ['Water.Simulate', 'Water.Draw'],
    files: [
      'Plugins/WorldFX/Water/Private/WaterModule.cpp',
      'Plugins/WorldFX/Water/Private/WaterMath.h',
    ],
    symbols: ['WaterModule', 'WaterMath'],
  },
  {
    match: /^VolumetricCloud\./,
    system: 'volumetric clouds',
    examples: ['VolumetricCloud.Render'],
    files: [
      'Plugins/WorldFX/VolumetricCloud/Private/VolumetricCloudModule.cpp',
      'Plugins/WorldFX/VolumetricCloud/Private/VolumetricCloudMath.h',
    ],
    symbols: ['VolumetricCloudModule', 'VolumetricCloudMath'],
  },
  {
    match: /^(VirtualShadowMap|VSM)\./,
    system: 'virtual shadow maps',
    examples: ['VirtualShadowMap.PageAlloc', 'VirtualShadowMap.Render'],
    files: [
      'Plugins/Rendering/VirtualShadowMap/Private/VirtualShadowMapModule.cpp',
      'Plugins/Rendering/VirtualShadowMap/Public/VirtualShadowMap/VsmMath.h',
    ],
    symbols: ['VirtualShadowMapModule', 'VsmMath'],
  },
  {
    match: /^SurfaceCache\./,
    system: 'surface cache atlas',
    examples: ['SurfaceCache.Capture', 'SurfaceCache.Blit'],
    files: [
      'Plugins/Rendering/SurfaceCache/Private/SurfaceCacheModule.cpp',
      'Plugins/Rendering/SurfaceCache/Private/BuddyAtlasAllocator.h',
    ],
    symbols: ['SurfaceCacheModule', 'BuddyAtlasAllocator'],
  },
  {
    match: /^VoxelSDF\./,
    system: 'voxel SDF streaming',
    examples: ['VoxelSDF.Bake', 'VoxelSDF.Stream'],
    files: [
      'Plugins/Rendering/VoxelSDF/Private/VoxelSDFModule.cpp',
      'Plugins/Rendering/VoxelSDF/Private/VoxelSDFStreaming.h',
    ],
    symbols: ['VoxelSDFModule', 'VoxelSDFStreaming'],
  },
  {
    match: /^(Diag|IDiag)\./,
    system: 'IDiag counters',
    examples: ['Diag.Snapshot'],
    files: [
      'Plugins/Foundation/Common/Diag/Private/DiagModule.cpp',
      'Plugins/Foundation/Common/Diag/Public/Diag/IDiag.h',
    ],
    symbols: ['IDiagService', 'FDiagSubsystemSnapshot', 'CopySnapshots'],
  },
]);

/// @brief The directories the fallback filename scan walks (relative to the repo root).
const SCAN_ROOTS = Object.freeze(['Engine', 'Plugins', 'Projects', 'Samples']);

/// @brief The extensions the scan considers "source".
const SCAN_EXTENSIONS = Object.freeze(['.cpp', '.h', '.hpp', '.inl', '.glsl', '.vert', '.frag', '.comp']);

/// @brief The hard cap on how many files one fallback scan visits (a report must stay fast).
const SCAN_FILE_LIMIT = 20000;

/**
 * @brief Resolves `Target` against the curated table.
 *
 * @param {string} target A task / pass name (`Render.SceneClearPass`, `TaskGraph.Wait`, ...).
 * @returns {{target:string, system:string, symbols:string[], files:string[], matched:boolean}}
 */
export function describeTarget(target) {
  const name = String(target ?? '');
  const entry = SOURCE_MAP.find((candidate) => candidate.match.test(name));
  if (entry === undefined) {
    return { target: name, system: 'unmapped', symbols: deriveSymbols(name), files: [], matched: false };
  }
  return {
    target: name,
    system: entry.system,
    symbols: [...entry.symbols],
    files: [...entry.files],
    matched: true,
  };
}

/// @brief Derives grep-able identifiers out of a name the table does not know.
function deriveSymbols(name) {
  const symbols = new Set();
  if (name.length > 0) {
    symbols.add(name);
  }
  for (const segment of name.split(/[._]/)) {
    if (segment.length >= 4) {
      symbols.add(segment);
    }
  }
  return [...symbols];
}

/// @brief `true` when `absolute` is a readable regular file.
function isFile(absolute) {
  try {
    return fs.statSync(absolute).isFile();
  } catch {
    return false;
  }
}

/// @brief Reads a bounded prefix of `absolute` (a scan must never load a 50 MiB generated file).
function readPrefix(absolute, limitBytes = 512 * 1024) {
  try {
    const handle = fs.openSync(absolute, 'r');
    try {
      const buffer = Buffer.alloc(limitBytes);
      const read = fs.readSync(handle, buffer, 0, limitBytes, 0);
      return buffer.subarray(0, read).toString('utf8');
    } finally {
      fs.closeSync(handle);
    }
  } catch {
    return '';
  }
}

/**
 * @brief Walks `SCAN_ROOTS` for a file whose NAME carries the most specific token of `Target`.
 *
 * Deliberately shallow and bounded: it stops after `limit` files or as soon as it has a handful of
 * hits, and it never reads a file it did not already decide to open. That keeps `analyze --repo-root`
 * fast enough to run on every capture.
 *
 * @param {string} repoRoot
 * @param {string} target
 * @param {number} [limit=4000]
 * @returns {string[]} Repo-relative candidate paths (at most 5).
 */
export function scanForTarget(repoRoot, target, limit = SCAN_FILE_LIMIT) {
  const tokens = deriveSymbols(target)
    .map((symbol) => symbol.replace(/[^A-Za-z0-9]/g, ''))
    .filter((symbol) => symbol.length >= 4)
    .map((symbol) => symbol.toLowerCase());
  if (tokens.length === 0) {
    return [];
  }
  const hits = [];
  let visited = 0;

  const walk = (relativeDir) => {
    if (visited >= limit || hits.length >= 5) {
      return;
    }
    let entries;
    try {
      entries = fs.readdirSync(path.join(repoRoot, relativeDir), { withFileTypes: true });
    } catch {
      return;
    }
    for (const entry of entries) {
      if (visited >= limit || hits.length >= 5) {
        return;
      }
      const relative = path.posix.join(relativeDir, entry.name);
      if (entry.isDirectory()) {
        if (entry.name === 'build' || entry.name === 'Saved' || entry.name === '.git' || entry.name === 'ThirdParty') {
          continue;
        }
        walk(relative);
        continue;
      }
      if (!SCAN_EXTENSIONS.includes(path.extname(entry.name).toLowerCase())) {
        continue;
      }
      visited += 1;
      const stem = entry.name.toLowerCase();
      if (tokens.some((token) => stem.includes(token))) {
        hits.push(relative);
      }
    }
  };

  for (const root of SCAN_ROOTS) {
    if (!fs.existsSync(path.join(repoRoot, root))) {
      continue;
    }
    walk(root);
  }
  return hits;
}

/**
 * @brief Maps one hotspot name onto concrete, verified source locations.
 *
 * @param {string} target
 * @param {object} [options]
 * @param {string|null} [options.repoRoot] When set, every candidate is checked on disk.
 * @param {boolean} [options.verify=true] Also look for the symbol inside the matched file.
 * @param {boolean} [options.scan] Force the filename scan even when the table matched.
 * @returns {{target:string, system:string, matched:boolean, symbols:string[], files:Array<object>, scanned:string[]}}
 */
export function mapHotspot(target, options = {}) {
  const description = describeTarget(target);
  const repoRoot = options.repoRoot ? path.resolve(options.repoRoot) : null;
  const verify = options.verify !== false;

  const files = description.files.map((relative) => {
    if (repoRoot === null) {
      return { path: relative, exists: null, symbolFound: null, symbolsMatched: [] };
    }
    const absolute = path.join(repoRoot, relative);
    const exists = isFile(absolute);
    let symbolsMatched = [];
    if (exists && verify) {
      const text = readPrefix(absolute);
      // The task name is a string literal in the emitting translation unit, so a plain substring test
      // is exactly the right (and cheapest) signal.
      if (text.includes(description.target)) {
        symbolsMatched = [description.target];
      } else {
        symbolsMatched = description.symbols.filter((symbol) => text.includes(symbol));
      }
    }
    return {
      path: relative,
      exists,
      symbolFound: exists && verify ? symbolsMatched.length > 0 : null,
      symbolsMatched,
    };
  });

  let scanned = [];
  if (repoRoot !== null) {
    const needsScan = options.scan === true || files.every((file) => file.exists !== true);
    if (needsScan) {
      scanned = scanForTarget(repoRoot, description.target, options.scanLimit);
    }
  }

  return {
    target: description.target,
    system: description.system,
    matched: description.matched,
    symbols: description.symbols,
    files,
    scanned,
  };
}

/**
 * @brief `mapHotspot` over a list, deduplicated and ordered.
 * @param {string[]} targets
 * @param {object} [options] Forwarded to `mapHotspot`.
 * @returns {Array<object>}
 */
export function mapHotspots(targets, options = {}) {
  const seen = new Set();
  const results = [];
  for (const target of Array.isArray(targets) ? targets : []) {
    const name = String(target ?? '');
    if (name.length === 0 || seen.has(name)) {
      continue;
    }
    seen.add(name);
    results.push(mapHotspot(name, options));
  }
  return results;
}

/**
 * @brief The file paths of one mapping that are worth showing (verified first, then scanned).
 * @param {object} mapping A `mapHotspot` result.
 * @param {number} [limit=3]
 * @returns {string[]}
 */
export function preferredFiles(mapping, limit = 3) {
  const verified = (mapping?.files ?? []).filter((file) => file.exists === true).map((file) => file.path);
  const unverified = (mapping?.files ?? []).filter((file) => file.exists !== true).map((file) => file.path);
  return [...verified, ...(mapping?.scanned ?? []), ...unverified].slice(0, limit);
}

export default { SOURCE_MAP, describeTarget, mapHotspot, mapHotspots, scanForTarget, preferredFiles };
