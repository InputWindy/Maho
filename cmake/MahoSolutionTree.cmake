# Visual Studio solution folders that mirror the on-disk directory tree.
#
# The VS generator emits every target at the solution root unless the target carries a FOLDER
# property AND the global USE_FOLDERS property is ON. Maho has dozens of targets spread across
# Engine/, Plugins/, Projects/, Samples/ and ThirdParty/, so a flat solution hides which layer a
# target belongs to and forces the reader to search by target name. This module gives every target
# a nested solution folder equal to its real source directory relative to the repository root --
# `Engine/Core`, `Plugins/Foundation/Common/Archive`, `Projects/JimaoGame/App/Jimao3A`, ... -- so the Solution
# Explorer matches the directory tree in Explorer.
#
# `maho_apply_solution_tree()` must run after the last `add_subdirectory()` so every target exists.
# A target that already sets FOLDER explicitly keeps that value (escape hatch for a virtual folder
# that does not match disk). CMake's own predefined targets (ALL_BUILD / INSTALL / ZERO_CHECK /
# RUN_TESTS / PACKAGE) are not buildsystem targets and stay in `CMakePredefinedTargets`.
#
# FOLDER affects the generated .sln only: it never changes compilation, linking or output paths.

# FOLDER is ignored by the generators unless this global property is enabled.
set_property(GLOBAL PROPERTY USE_FOLDERS ON)

# Collect the source-tree directories CMake has processed so far (BFS from the repository root).
# `SUBDIRECTORIES` is a directory property listing the subdirectories already added, which makes
# this independent of how deep a directory sits or whether it was added conditionally.
function(_maho_collect_source_dirs out_var)
	set(_maho_pending "${CMAKE_SOURCE_DIR}")
	set(_maho_dirs "")
	while(_maho_pending)
		list(POP_FRONT _maho_pending _maho_dir)
		list(APPEND _maho_dirs "${_maho_dir}")
		get_property(_maho_subdirs DIRECTORY "${_maho_dir}" PROPERTY SUBDIRECTORIES)
		list(APPEND _maho_pending ${_maho_subdirs})
	endwhile()
	set(${out_var} "${_maho_dirs}" PARENT_SCOPE)
endfunction()

# ── Per-project file tree (filters inside a .vcxproj) ────────────────────────────────────────────
#
# The solution folders above cover the projects. Inside a project, VS groups the FILES into virtual
# filters, which CMake fills by file type by default: every header in `Header Files`, every source in
# `Source Files`. That hides `Public/` vs `Private/` and the nested module directories. This helper
# assigns each source of a target to a filter equal to its real directory:
#
#   - files under the target's source directory  -> path relative to it (`Private/Base`, `Public/Core`);
#   - files under the target's binary directory  -> `Generated/...` (the generated `<Plugin>Api.h`);
#   - other in-repo files (GlobalNewOverride.cpp, ThirdParty/lua) -> their repository-relative path;
#   - anything outside the repository -> `External`.
#
# `source_group()` is scoped to the directory that created the target, so this must be called from
# that directory after the target's sources are complete. It is idempotent, and root-level files are
# deliberately left alone (a project with one file should not gain a pointless folder).

function(maho_group_sources target)
	if(NOT CMAKE_GENERATOR MATCHES "^Visual Studio")
		return()
	endif()
	if(NOT TARGET ${target})
		message(FATAL_ERROR "maho_group_sources: unknown target '${target}'.")
	endif()

	get_target_property(_maho_grouped ${target} MAHO_SOURCE_GROUPS_APPLIED)
	if(_maho_grouped)
		return()
	endif()
	set_target_properties(${target} PROPERTIES MAHO_SOURCE_GROUPS_APPLIED TRUE)

	get_target_property(_maho_sources ${target} SOURCES)
	if(NOT _maho_sources)
		return()
	endif()

	get_target_property(_maho_src_dir ${target} SOURCE_DIR)
	get_target_property(_maho_bin_dir ${target} BINARY_DIR)

	set(_maho_filters "")
	set(_maho_group_files "")
	foreach(_maho_file IN LISTS _maho_sources)
		# Generator expressions are not files (e.g. $<TARGET_OBJECTS:...>).
		if(_maho_file MATCHES "^\\$<")
			continue()
		endif()

		get_filename_component(_maho_abs "${_maho_file}" ABSOLUTE BASE_DIR "${_maho_src_dir}")

		file(RELATIVE_PATH _maho_rel "${_maho_src_dir}" "${_maho_abs}")
		if(NOT _maho_rel MATCHES "^\\.\\.")
			# Inside the project: mirror the source tree exactly.
			get_filename_component(_maho_filter "${_maho_rel}" DIRECTORY)
		else()
			file(RELATIVE_PATH _maho_rel "${_maho_bin_dir}" "${_maho_abs}")
			if(NOT _maho_rel MATCHES "^\\.\\.")
				# Generated file: keep the build-side subdirectory (`Generated/<Plugin>`).
				get_filename_component(_maho_filter "${_maho_rel}" DIRECTORY)
				if(NOT _maho_filter OR _maho_filter STREQUAL ".")
					set(_maho_filter "Generated")
				endif()
			else()
				file(RELATIVE_PATH _maho_rel "${CMAKE_SOURCE_DIR}" "${_maho_abs}")
				if(NOT _maho_rel MATCHES "^\\.\\.")
					get_filename_component(_maho_filter "${_maho_rel}" DIRECTORY)
				else()
					set(_maho_filter "External")
				endif()
			endif()
		endif()

		if(NOT _maho_filter OR _maho_filter STREQUAL ".")
			# Root-level file: leave it at the project root.
			continue()
		endif()
		string(REPLACE "\\" "/" _maho_filter "${_maho_filter}")
		list(APPEND _maho_filters "${_maho_filter}")
		list(APPEND _maho_group_files "${_maho_abs}")
	endforeach()

	list(LENGTH _maho_group_files _maho_count)
	if(_maho_count EQUAL 0)
		return()
	endif()
	math(EXPR _maho_last "${_maho_count} - 1")

	# Group files by filter; one source_group() call per filter keeps the .filters file minimal.
	set(_maho_unique_filters ${_maho_filters})
	list(REMOVE_DUPLICATES _maho_unique_filters)
	foreach(_maho_filter IN LISTS _maho_unique_filters)
		set(_maho_files "")
		foreach(_maho_i RANGE 0 ${_maho_last})
			list(GET _maho_filters ${_maho_i} _maho_candidate)
			if(_maho_candidate STREQUAL _maho_filter)
				list(GET _maho_group_files ${_maho_i} _maho_file)
				list(APPEND _maho_files "${_maho_file}")
			endif()
		endforeach()
		source_group("${_maho_filter}" FILES ${_maho_files})
	endforeach()
endfunction()

function(maho_apply_solution_tree)
	if(NOT CMAKE_GENERATOR MATCHES "^Visual Studio")
		# Ninja / Makefile generators have no solution folders; do nothing rather than leave
		# properties that only one IDE understands.
		return()
	endif()

	_maho_collect_source_dirs(_maho_dirs)
	foreach(_maho_dir IN LISTS _maho_dirs)
		get_property(_maho_targets DIRECTORY "${_maho_dir}" PROPERTY BUILDSYSTEM_TARGETS)
		foreach(_maho_target IN LISTS _maho_targets)
			# Respect an explicit FOLDER (targets may opt into a virtual folder).
			get_target_property(_maho_folder ${_maho_target} FOLDER)
			if(_maho_folder)
				continue()
			endif()

			# A target belongs where its CMakeLists lives; fall back to the directory being
			# scanned for the rare target that exposes no SOURCE_DIR (pure INTERFACE libraries).
			get_target_property(_maho_src ${_maho_target} SOURCE_DIR)
			if(NOT _maho_src)
				set(_maho_src "${_maho_dir}")
			endif()

			file(RELATIVE_PATH _maho_rel "${CMAKE_SOURCE_DIR}" "${_maho_src}")
			string(REPLACE "\\" "/" _maho_rel "${_maho_rel}")

			# Targets in the repository root stay there; ignore out-of-tree targets.
			if(_maho_rel STREQUAL "." OR _maho_rel STREQUAL "" OR _maho_rel MATCHES "^\\.\\./")
				continue()
			endif()

			set_target_properties(${_maho_target} PROPERTIES FOLDER "${_maho_rel}")
		endforeach()
	endforeach()
endfunction()