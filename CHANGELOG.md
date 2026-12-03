# Changelog

## 1.0.6 — 2026-12-03

- Removed the "Structure Not Checked" pre-analysis confirmation prompt when running automatic bake grouping (`run_hp_analysis`).
- Increased updater socket timeout to 30 seconds and added automatic cancelable retries (up to 3 attempts) for transient network/timeout errors in `bg_update.py`.

## 1.0.5 — 2026-12-02

- Simplified automatic and default subgroup naming to `<AssetTaskName>_001`, `<AssetTaskName>_002`, ... instead of category names like `Bolts_008` / `Wires_001` / `ZBrush_Medium_001`, while preventing duplicate asset prefixes in final export names (`<AssetTaskName>_001_high_001` / `<AssetTaskName>_001_low`).
- Removed the unused "Preparation Tools" section (Combine, Separate, Find ZBrush, Check Before Analyze, Color HP, Keep HP) from the Create Asset Task panel.
- Removed the "Find Sim" and "Add to Act" action buttons from the Review Bake Master panel.

## 1.0.4 — 2026-11-28

- Fixed a Windows file-locking bug where the drag-and-drop installer's shelf button kept `launcher.py` open during `exec()`, causing staged updates that modified `launcher.py` to roll back on Maya restart.
- Restored byte-for-byte `launcher.py` compatibility with `1.0.1` / `1.0.2` so existing installations upgrade seamlessly to `1.0.4` via the built-in online updater without reinstalling the shelf button.
- Added a regression test ensuring the shelf button command closes `launcher.py` before calling `exec()`.

## 1.0.3 — 2026-11-28

- Native C++ performance upgrades (`bg_math_core.cpp`): zero-copy `float64` buffer protocol (`array.array('d')`), cache-friendly longest-extent iterative KDTree, BVH-accelerated surface matching (`calculate_surface_match`), extended `PointCloudIndex` (`min_distance` / `coverage_stats`), stronger spatial hashing, and `/O2 /GL /LTCG /W4` CMake alignment.
- Worker & Maya runtime optimizations: cached `PointCloudIndex` reuse in `HPGroupingWorker`, zero-copy buffers in `LPMatchingWorker`, `MMeshIntersector` + AABB pruning for Cage fitting and intersection detection, compressed vertex range selection for independent island vertex colors, O(1) DAG prefix check for `is_descendant_of`, and dynamic runtime module unloading on reload.
- Fixed active-window disabling during LP caching, added cancel responsiveness during edge stats collection, removed redundant bounding-box queries, and eliminated all bare `except:` clauses.
- Completed Japanese and Russian workflow translations in `bg_localization.py` with automated localization parity tests, and added an automated 6-ABI GitHub Actions release workflow.
- Existing 1.0.1 / 1.0.2 installations can update directly to 1.0.3 through the built-in updater (because the native `.pyd` module is upgraded, Maya will stage the update and apply it automatically after restarting Maya).

## 1.0.2 — 2026-09-29

- Restored automatic hiding of newly generated final models while preserving source-model visibility and the state present before export.
- Combined HP analysis and LP assignment into one Automatic Bake Groups workflow, with LP matching following successful HP grouping for the same chapter.
- Kept public in-plugin updates: 1.0.1 installations can update directly to 1.0.2. Version 1.0.0 still requires one manual installation of 1.0.1 or a later complete package.

## 1.0.1 — 2026-09-29

- Added public GitHub Release updates without accounts, activation, tokens, signatures or encrypted payloads.
- Enabled automatic updates by default, with an opt-out checkbox and a manual check/download/apply action.
- Added idle-time Python reloads; changed native modules already loaded in Maya are staged until Maya restarts and the plugin is opened again.
- Added release checksums, safe archive extraction, update staging and transaction rollback; source checkouts are excluded from automatic replacement.
- Changed the website action to open the project repository homepage.
- Kept complete drag-and-drop installers. Version 1.0.0 users must install 1.0.1 manually once because 1.0.0 has no updater.

## 1.0.0 — 2026-09-29

First open-source Bake Master release.

- Removed activation, encrypted credential storage, machine binding, revocation and runtime authorization checks from Python and native code.
- Rebuilt native geometry modules for Maya 2022–2027 without private build inputs.
- Reduced the interface to Auto Grouping and Asset Tasks; removed the Manual Correction page.
- Preserved optimized native matching, Cage, island ID colors, chapter export and source-scene protection.
- Retained fixes for FBX filenames, final group membership and low-poly visibility after export.
- Replaced version-stacked source and the commercial update channel with one source tree, a transactional installer, build scripts and versioned GitHub Releases.
- Published Python/C++ source under GPL v3 with upstream and third-party attribution.
