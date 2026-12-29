# ---------------------------------------------------------------------------
# USMProject - a dependency-clean native reimplementation of the Ultimate Spider-Man
# (2005) engine.
#
# INDEPENDENCE CONTRACT -- read before adding anything.
#
# This tree must never include, link or depend on USM_src_code-main/. That
# directory is a read-only reverse-engineering corpus that patches a running
# retail process: it needs Var<T>, REDIRECT, CDECL_CALL, VALIDATE_* and hardcoded
# addresses in 0x00401000-0x00988000. None of that is available here and none of
# it is wanted. Document the observed interface and cite the reference.
# Use independent implementations and synthetic fixtures.
#
# Consequences enforced below:
#   * no target_include_directories pointing into the retail evidence tree
#   * external SDKs are opt-in and confined to host tools
#   * no FetchContent / ExternalProject / find_package
#   * no compile definitions named after retail symbols
# ---------------------------------------------------------------------------
cmake_minimum_required(VERSION 3.16)

set(version_file "${CMAKE_CURRENT_SOURCE_DIR}/../launcher/version.txt")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${version_file}")
file(STRINGS "${version_file}" project_version LIMIT_COUNT 1)
project(USMProject
        VERSION "${project_version}"
        DESCRIPTION "Native reimplementation of the Ultimate Spider-Man (2005) engine"
        LANGUAGES CXX)

# ---------------------------------------------------------------------------
# Options
# ---------------------------------------------------------------------------
option(OPENUSM_BUILD_TESTS "Build the USMProject test suite" ON)
option(OPENUSM_BUILD_TOOLS "Build the USMProject host tools" ON)
option(OPENUSM_WERROR      "Treat warnings as errors" OFF)
option(OPENUSM_VULKAN      "Build the optional Vulkan backend for the Windows viewer" OFF)
option(OPENUSM_LINUX_GAME "[linux-port] Build the native SDL/Vulkan game frontend (port/linux)" OFF)

# The Remaster edition is a set of extra files, listed in remaster_files.txt.
# A tree without them builds the Original edition alone; nothing else changes.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tools/remaster_viewer.inl")
  set(OPENUSM_HAS_REMASTER_FILES ON)
else()
  set(OPENUSM_HAS_REMASTER_FILES OFF)
endif()
option(OPENUSM_REMASTER "Build the Remaster edition into the Windows viewer" ${OPENUSM_HAS_REMASTER_FILES})
if(OPENUSM_REMASTER AND NOT OPENUSM_HAS_REMASTER_FILES)
  message(FATAL_ERROR "OPENUSM_REMASTER=ON needs the Remaster source files (tools/remaster_*)")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()

# ---------------------------------------------------------------------------
# Warnings. Applied target-by-target below, not globally, so that nothing
# outside this tree is affected.
# ---------------------------------------------------------------------------
set(OPENUSM_WARNINGS)
if(MSVC)
  # MinGW is the build that is kept free of warnings; here only the common ones.
  list(APPEND OPENUSM_WARNINGS /W3 /permissive-)
  add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:/utf-8;/bigobj>")
  add_compile_definitions(NOMINMAX= _USE_MATH_DEFINES _CRT_SECURE_NO_WARNINGS)
  # Some corpus walks and the viewer need more than the 1 MB of stack that this linker gives.
  add_link_options(/STACK:16777216)
  # The programs run without installing the Visual C++ runtime.
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  if(OPENUSM_WERROR)
    list(APPEND OPENUSM_WARNINGS /WX)
  endif()
else()
  list(APPEND OPENUSM_WARNINGS
       -Wall -Wextra -Wpedantic
       -Wshadow -Wconversion -Wsign-conversion
       -Wcast-qual -Wold-style-cast -Wnon-virtual-dtor
       -Wdouble-promotion -Wnull-dereference
       -Wimplicit-fallthrough)
  if(OPENUSM_WERROR)
    list(APPEND OPENUSM_WARNINGS -Werror)
  endif()
endif()

# ---------------------------------------------------------------------------
# USMProject_core -- the engine library.
#
# Deliberately small. It holds the logging, Result<T,E>, StringHash, byte reader,
# aligned buffer and filesystem abstraction, plus the extracted format parsers.
# It also holds the first renderer-independent pieces extracted from the viewer:
# the fork-join helpers and the software panel canvas used by menus and the HUD.
# ---------------------------------------------------------------------------
add_library(USMProject_core STATIC
  engine/mods/mod_manifest.cpp # MODS: format
  engine/mods/mod_library.cpp # MODS: order and settings
  engine/mods/mod_conflicts.cpp # MODS: priority
  engine/mods/mod_model.cpp # MODS: GLB
  engine/core/log.cpp
  engine/core/error.cpp
  engine/core/string_hash.cpp
  engine/core/aligned_buffer.cpp
  engine/core/file_system.cpp
  engine/core/parallel.cpp
  engine/core/script_machine.cpp
  engine/core/chuck_vm.cpp
  engine/format/mash_info_struct.cpp
  engine/format/generic_mash.cpp
  engine/format/generic_mash_header.cpp
  engine/format/mash_container.cpp
  engine/format/resource_pack.cpp
  engine/format/pcpack_directory.cpp
  engine/format/pcpack_texture_patch.cpp
  engine/format/pc_ifl.cpp
  engine/format/pc_level_catalog.cpp
  engine/format/pc_scene.cpp
  engine/format/pc_script.cpp
  engine/format/pc_mission_table.cpp
  engine/format/pcmesh.cpp
  engine/format/pcanim.cpp
  engine/format/pcanim_channels.cpp
  engine/format/pcanim_preview.cpp
  engine/format/pose_blend.cpp
  engine/format/web_suit.cpp
  engine/format/pc_panel.cpp
  engine/format/ai_state_graph.cpp
  engine/format/wave_bank.cpp
  engine/format/sound_alias.cpp
  engine/format/audio_box.cpp
  engine/format/entity_sounds.cpp
  engine/format/token_def.cpp
  engine/format/dds.cpp
  engine/format/pcmesh_vertex.cpp
  engine/format/pcmesh_geometry.cpp
  engine/format/pcmesh_decode.cpp
  engine/format/dds_image.cpp
  engine/resource/pack.cpp
  engine/resource/sound_bank.cpp
  engine/resource/resource_registry.cpp
  engine/resource/resource_key_type.cpp
  engine/resource/texture.cpp
  engine/world/walk_controller.cpp
  engine/world/world_stick.cpp
  engine/world/foot_capsule.cpp
  engine/world/spider_camera.cpp
  engine/world/collision_surface.cpp
  engine/world/actor_clips.cpp
  engine/world/campaign.cpp
  engine/world/swing_state.cpp
  engine/world/web_rope.cpp
  engine/world/web_zip.cpp
  engine/world/web_splat.cpp
  engine/world/swing_audio.cpp
  engine/world/sound_mix.cpp
  engine/world/city_audio.cpp
  engine/world/rumble.cpp
  engine/world/jump_types.cpp
  engine/world/als_machine.cpp
  engine/world/als_mocomp.cpp
  engine/world/flight_motion.cpp
  engine/world/als_meta_anim.cpp
  engine/world/als_movement.cpp
  engine/world/combo_system.cpp
  engine/world/target_select.cpp
  engine/world/object_throw.cpp
  engine/world/bounce_probe.cpp
  engine/world/enemy_combat.cpp
  engine/world/enemy_weapon.cpp
  engine/world/boss_graph.cpp
  engine/world/boss_jump.cpp
  engine/world/venom_roof.cpp
  engine/world/sable_plaza.cpp
  engine/world/carnage_arena.cpp
  engine/world/electro_posts.cpp
  engine/world/enemy_ai.cpp
  engine/world/street_ai.cpp
    engine/world/mission_natives.cpp
    engine/world/mission_world.cpp
    engine/world/polytube.cpp
    engine/world/progress_display.cpp
  engine/world/script_effects.cpp
  engine/world/script_solids.cpp
  engine/world/held_pose.cpp
  engine/world/tracking_panel.cpp
  engine/world/comic_page.cpp
    engine/world/ai_team.cpp
    engine/world/combat_rules.cpp
    engine/world/hero_vitals.cpp
    engine/world/combat_motion.cpp
  engine/world/combat_hits.cpp
  engine/world/web_combat.cpp
  engine/world/ragdoll.cpp
  engine/world/victim_reaction.cpp
  engine/world/comic_fx.cpp
  engine/world/terrain_decal.cpp
  engine/world/debris.cpp
  engine/world/far_building.cpp
  engine/format/aeps.cpp
  engine/world/aeps_sim.cpp
  engine/world/hud_widgets.cpp
  engine/world/mini_map.cpp
  engine/world/zoom_map.cpp
  engine/world/chase_meter.cpp
  engine/world/race_widgets.cpp
  engine/world/race_natives.cpp
  engine/world/event_natives.cpp
  engine/world/open_city.cpp
  engine/world/path_follow.cpp
  engine/world/prop_throw.cpp
  engine/world/arrest.cpp
  engine/world/script_actors.cpp
  engine/world/npc_interactions.cpp
  engine/world/chopper_pilot.cpp
  engine/format/path_graph.cpp
  engine/format/map_triggers.cpp
  engine/world/timer_widget.cpp
  engine/world/subtitles.cpp
    engine/world/als_params.cpp
    engine/format/cut_scene.cpp
    engine/format/ai_interaction.cpp
    engine/world/interaction.cpp
    engine/world/limbo.cpp
    engine/world/glass_house.cpp
    engine/world/script_traffic.cpp
    engine/world/car_combat.cpp
    engine/world/car_fights.cpp
    engine/format/generic_rig.cpp
    engine/world/cut_scene_cast.cpp
    engine/format/scene_stream.cpp
    engine/format/pcmorph.cpp
    engine/format/entity_variant.cpp
    engine/format/entity_geometry.cpp
    engine/format/gab_database.cpp
    engine/format/conglomerate_nodes.cpp
    engine/format/placed_entities.cpp
    engine/format/breakable.cpp
    engine/world/vehicle_appearance.cpp
    engine/world/traffic_drive.cpp
    engine/world/parked_cars.cpp
    engine/world/traffic_signal.cpp
    engine/world/gab_manager.cpp
    engine/world/pedestrians.cpp
  engine/world/sky_ocean.cpp
  engine/world/shadows.cpp
  engine/world/atmosphere.cpp
  engine/world/rain_system.cpp
  engine/world/city_gradients.cpp
  engine/format/city_lod.cpp
  engine/format/colmesh.cpp
  engine/world/static_collision.cpp
  engine/world/district_streaming.cpp
  engine/world/district_locks.cpp
  engine/world/district_versions.cpp
  engine/world/pause_menu.cpp
  engine/world/pause_status.cpp
  engine/world/message_log.cpp
  engine/world/input_bindings.cpp
  engine/world/frontend_credits.cpp
  engine/world/mission_hints.cpp
  engine/world/mission_text.cpp
  engine/world/control_texts.cpp
  engine/world/unlockables.cpp
  engine/world/save_game.cpp
  engine/world/progression.cpp
  engine/world/save_load_menu.cpp
  engine/render/canvas.cpp
  engine/render/model_view.cpp
  engine/render/material_depth.cpp
  engine/render/material_surface.cpp
)

target_include_directories(USMProject_core PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/engine>
  $<INSTALL_INTERFACE:include/USMProject>
)

target_compile_options(USMProject_core PRIVATE ${OPENUSM_WARNINGS})

# 32-bit GCC defaults to x87 floating point. Collision, skinning and the panel
# canvas are float-heavy, and SSE2 also matches the rounding of 64-bit builds.
if(CMAKE_SIZEOF_VOID_P EQUAL 4 AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  target_compile_options(USMProject_core PUBLIC "$<$<COMPILE_LANGUAGE:CXX>:-msse2;-mfpmath=sse>")
endif()

set_target_properties(USMProject_core PROPERTIES
  POSITION_INDEPENDENT_CODE ON
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN ON
)

# engine/core/parallel uses std::thread outside Windows.
if(UNIX)
  target_link_libraries(USMProject_core PUBLIC pthread)
endif()

# std::filesystem needs an explicit link with GCC 8 and with some MinGW runtimes.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 9.0)
  target_link_libraries(USMProject_core PUBLIC stdc++fs)
endif()

# ---------------------------------------------------------------------------
# USMProject_tests -- the test suite.
#
# The harness is hand-written (tests/test_harness.h) rather than googletest,
# because USM_src_code-main/third_party/googletest is absent and this tree must
# not depend on that tree for anything, including its test framework.
# ---------------------------------------------------------------------------
if(OPENUSM_BUILD_TESTS)
  enable_testing()

  add_executable(USMProject_tests
    tests/test_main.cpp
    tests/test_mods.cpp # MODS: data-only library
    tests/test_core.cpp
    tests/test_generic_mash_header.cpp
    tests/test_mash_info_struct.cpp
    tests/test_generic_mash.cpp
    tests/test_mash_container.cpp
    tests/test_retail_string_hash.cpp
    tests/test_resource_pack.cpp
    tests/test_pcpack_directory.cpp
    tests/test_pcpack_texture_patch.cpp
    tests/test_pc_level_catalog.cpp
    tests/test_quad_routes.cpp  # PC region metadata and boundary probes
    tests/test_pc_mission_table.cpp
    tests/test_campaign.cpp
    tests/test_directory_index.cpp
    tests/test_pcpack_payload.cpp
    tests/test_pack_dependencies.cpp
    tests/test_pcmesh_container.cpp
    tests/test_pcanim.cpp
    tests/test_pcanim_channels.cpp
    tests/test_ai_state_graph.cpp
    tests/test_directory_texture.cpp
    tests/test_dds_bounds.cpp
    tests/test_dds_image.cpp
    tests/test_pc_ifl.cpp
    tests/test_pcmesh_decode.cpp
    tests/test_resource_index.cpp
    tests/test_resource_registry.cpp
    tests/test_resource_key_type.cpp
    tests/test_texture.cpp
    tests/test_pcmesh.cpp
    tests/test_wave_bank.cpp
    tests/test_canvas.cpp
    tests/test_body_light.cpp
    tests/test_script_machine.cpp
    tests/test_swing_state.cpp
    tests/test_pose_blend.cpp
    tests/test_web_rope.cpp
    tests/test_web_zip.cpp
    tests/test_spider_camera.cpp
    tests/test_swing_audio.cpp
    tests/test_sound_mix.cpp
    tests/test_jump_types.cpp
    tests/test_chuck_vm.cpp
    tests/test_als_machine.cpp
    tests/test_als_mocomp.cpp
    tests/test_als_zip_physics.cpp  # action 210 state transition
    tests/test_world_stick.cpp
    tests/test_foot_capsule.cpp
    tests/test_als_meta_anim.cpp
    tests/test_als_movement.cpp
    tests/test_combo_system.cpp
    tests/test_target_select.cpp
    tests/test_object_throw.cpp
    tests/test_bounce_probe.cpp
    tests/test_enemy_combat.cpp
    tests/test_enemy_weapon.cpp
    tests/test_enemy_ai.cpp
    tests/test_boss_jump.cpp
    tests/test_street_ai.cpp
    tests/test_mission_natives.cpp
    tests/test_mission_world.cpp
    tests/test_script_effects.cpp
    tests/test_script_solids.cpp
    tests/test_held_pose.cpp
    tests/test_tracking_panel.cpp
    tests/test_comic_page.cpp
    tests/test_ai_team.cpp
    tests/test_mission_text.cpp
    tests/test_control_texts.cpp
    tests/test_controller_state.cpp
    tests/test_combat_rules.cpp
    tests/test_hero_vitals.cpp
    tests/test_combat_motion.cpp
    tests/test_combat_hits.cpp
    tests/test_web_combat.cpp
    tests/test_web_suit.cpp
    tests/test_victim_reaction.cpp
    tests/test_comic_fx.cpp
    tests/test_terrain_decal.cpp
    tests/test_aeps.cpp
    tests/test_hud_widgets.cpp
    tests/test_mini_map.cpp
    tests/test_token_def.cpp
    tests/test_zoom_map.cpp
    tests/test_chase_meter.cpp
    tests/test_race_widgets.cpp
    tests/test_open_city.cpp
    tests/test_city_replay.cpp # city replay controls
    tests/test_city_life.cpp
    tests/test_polytubes.cpp
    tests/test_tube_profile.cpp
    tests/test_flight_motion.cpp
    tests/test_path_follow.cpp
    tests/test_boss_chase.cpp
    tests/test_carnage_arena.cpp
    tests/test_electro_posts.cpp
    tests/test_electro_material.cpp
    tests/test_venom_roof.cpp
    tests/test_timer_widget.cpp
    tests/test_subtitles.cpp
    tests/test_s01_script.cpp
    tests/test_als_params.cpp
    tests/test_cut_scene.cpp
    tests/test_ai_interaction.cpp
    tests/test_interaction.cpp
    tests/test_limbo.cpp
    tests/test_glass_house.cpp
    tests/test_script_traffic.cpp
    tests/test_car_combat.cpp
    tests/test_cut_scene_cast.cpp
    tests/test_cutscene_release.cpp # bound hero on IGC exit
    tests/test_cutscene_pose.cpp # relative zones on retained objects
    tests/test_v12_hallway.cpp # V12 collision
    tests/test_s07_fire.cpp # S07 fire lifecycle
    tests/test_scene_stream.cpp
    tests/test_pcmorph.cpp
    tests/test_sky_ocean.cpp
    tests/test_shadows.cpp
    tests/test_material_depth.cpp
    tests/test_material_surface.cpp
    tests/test_entity_variant.cpp
    tests/test_entity_geometry.cpp
    tests/test_vehicle_appearance.cpp
    tests/test_traffic_drive.cpp
    tests/test_traffic_signal.cpp
    tests/test_gabs.cpp
    tests/test_pedestrians.cpp
    tests/test_city_lod.cpp
    tests/test_district_locks.cpp
    tests/test_district_versions.cpp
    tests/test_static_collision.cpp
    tests/test_draw_reach.cpp
    tests/test_debris.cpp
    tests/test_far_building.cpp
    tests/test_pause_menu.cpp
    tests/test_pause_status.cpp
    tests/test_frontend_content.cpp
    tests/test_unlockables.cpp
    tests/test_save_game.cpp
    tests/test_save_load_menu.cpp
    tests/test_vulkan_devices.cpp
  )

  # The enumeration tests use only the bundled Vulkan types, without a loader or GPU.
  set_source_files_properties(tests/test_vulkan_devices.cpp PROPERTIES
    INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/third_party/vulkan")
  target_include_directories(USMProject_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(USMProject_tests PRIVATE USMProject_core)
  if(MSVC)  # game folders with accents: the tests read their path from the environment as UTF-8
    target_sources(USMProject_tests PRIVATE tests/utf8.manifest)
  endif()
  include(tests/mods_fixtures.cmake) # MODS: embed synthetic test data
  target_compile_options(USMProject_tests PRIVATE ${OPENUSM_WARNINGS})

  add_test(NAME USMProject_tests COMMAND USMProject_tests)
  set_tests_properties(USMProject_tests PROPERTIES
    FAIL_REGULAR_EXPRESSION "\\[ FAIL \\]")
endif()

# ---------------------------------------------------------------------------
# USMProject tools -- host-side command line tools.
# ---------------------------------------------------------------------------
if(OPENUSM_BUILD_TOOLS)
  # Shared asset editing: copies only, original DDS header/layout preserved.
  add_executable(pack_texture tools/pack_texture.cpp)
  add_executable(pack_model tools/pack_model.cpp)
  get_filename_component(OPENUSM_REPOSITORY_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
  foreach(tool IN ITEMS pack_model pack_texture)
    target_link_libraries(${tool} PRIVATE USMProject_core)
    target_compile_options(${tool} PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:${OPENUSM_WARNINGS}>")
    target_compile_definitions(${tool} PRIVATE
      "$<$<COMPILE_LANGUAGE:CXX>:OPENUSM_REPOSITORY_ROOT=\"${OPENUSM_REPOSITORY_ROOT}\">")
  endforeach()

  # mash_dump: inspect a retail mash asset against the extracted parser.
  add_executable(mash_dump tools/mash_dump.cpp)
  target_link_libraries(mash_dump PRIVATE USMProject_core)
  target_compile_options(mash_dump PRIVATE ${OPENUSM_WARNINGS})

  # pack_ls: list the retail asset inventory by extension and size. Reads only.
  # Read-only: lists the library calls and literals of a retail mission script.
  add_executable(script_report tools/script_report.cpp)
  target_link_libraries(script_report PRIVATE USMProject_core)
  target_compile_options(script_report PRIVATE ${OPENUSM_WARNINGS})

  add_executable(pack_ls tools/pack_ls.cpp)
  target_link_libraries(pack_ls PRIVATE USMProject_core)
  target_compile_options(pack_ls PRIVATE ${OPENUSM_WARNINGS})

  # pack_verify: walk real .PCPACK files through the USMProject resource layer and
  # print the figures the P1 evidence artefacts claim. Its whole purpose is the
  # cross-check: the count it derives from the corpus is compared with the
  # committed numbers, and it prints the ones it actually found so a mismatch is
  # visible rather than asserted. Read-only; writes nothing.
  add_executable(pack_verify tools/pack_verify.cpp)
  target_link_libraries(pack_verify PRIVATE USMProject_core)
  target_compile_options(pack_verify PRIVATE ${OPENUSM_WARNINGS})

  # directory_verify: enumerate actual serialized generic and TL vectors.
  # This format reader does not choose a runtime resource or cross-pack winner.
  add_executable(directory_verify tools/directory_verify.cpp)
  target_link_libraries(directory_verify PRIVATE USMProject_core)
  target_compile_options(directory_verify PRIVATE ${OPENUSM_WARNINGS})

  add_executable(pcanim_verify tools/pcanim_verify.cpp)
  target_link_libraries(pcanim_verify PRIVATE USMProject_core)
  target_compile_options(pcanim_verify PRIVATE ${OPENUSM_WARNINGS})

  add_executable(pcanim_preview_verify tools/pcanim_preview_verify.cpp)
  target_link_libraries(pcanim_preview_verify PRIVATE USMProject_core)
  target_compile_options(pcanim_preview_verify PRIVATE ${OPENUSM_WARNINGS})

  # index_verify: prove the P2.2 name index answers exactly what the P2.1 linear
  # scan answered, over the real corpus, and measure the cost of each. Read-only.
  add_executable(index_verify tools/index_verify.cpp)
  target_link_libraries(index_verify PRIVATE USMProject_core)
  target_compile_options(index_verify PRIVATE ${OPENUSM_WARNINGS})

  # registry_verify: register all real packs and prove that every entry is
  # addressable by an explicit ResourceId, that resolve() agrees with the pack's
  # own directory, and that read() returns the same bytes. Read-only.
  add_executable(registry_verify tools/registry_verify.cpp)
  target_link_libraries(registry_verify PRIVATE USMProject_core)
  target_compile_options(registry_verify PRIVATE ${OPENUSM_WARNINGS})

  # keytype_verify: correlate the 70-row RESOURCE_KEY_TYPE table against the real
  # PC corpus and the real PCPACK directory types, and report what is MAPPED,
  # UNMAPPED, AMBIGUOUS or UNKNOWN. Read-only.
  add_executable(keytype_verify tools/keytype_verify.cpp)
  target_link_libraries(keytype_verify PRIVATE USMProject_core)
  target_compile_options(keytype_verify PRIVATE ${OPENUSM_WARNINGS})

  # texture_verify: the P2.6 end-to-end pipeline over the real corpus --
  # name -> retail hash -> candidates -> payload -> bounded DDS parse.
  # Read-only.
  add_executable(texture_verify tools/texture_verify.cpp)
  target_link_libraries(texture_verify PRIVATE USMProject_core)
  target_compile_options(texture_verify PRIVATE ${OPENUSM_WARNINGS})

  # Diagnostic Windows D3D9 viewer: explicit pack/row/mesh inputs only.
  # No D3DX, no retail process, no material/skeleton policy.
  if(WIN32)
    add_executable(asset_viewer_win32 WIN32 tools/asset_viewer_win32.cpp tools/game_audio_win32.cpp tools/player_music.cpp
                   tools/mods_runtime.cpp tools/collector_session.cpp tools/collector_video.cpp # MODS: in-memory resources and collector extras
                   tools/ui_language.cpp tools/controller_win32.cpp)
    if(OPENUSM_REMASTER)
      target_sources(asset_viewer_win32 PRIVATE tools/remaster_ui_win32.cpp)
    endif()
    target_compile_definitions(asset_viewer_win32 PRIVATE USMPROJECT_VERSION="${PROJECT_VERSION}" OPENUSM_REMASTER=$<BOOL:${OPENUSM_REMASTER}>)
    target_link_libraries(asset_viewer_win32 PRIVATE USMProject_core d3d9 comdlg32 comctl32 gdi32 gdiplus winmm xinput9_1_0 dinput8 dxguid windowscodecs ole32 uuid mfuuid)
    target_compile_options(asset_viewer_win32 PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:${OPENUSM_WARNINGS}>")
    include(cmake/movie_win32.cmake)
    target_link_libraries(asset_viewer_win32 PRIVATE usm_movie)
    # The packaged executables share one local icon.
    set(OPENUSM_GAME_ICON "" CACHE FILEPATH "GameIcon.ico from a local PC installation")
    if(NOT OPENUSM_GAME_ICON)
      set(OPENUSM_GAME_ICON "$ENV{OPENUSM_GAME_ICON}")
    endif()
    if(NOT "${OPENUSM_GAME_ICON}" STREQUAL "")
      if(NOT EXISTS "${OPENUSM_GAME_ICON}" OR IS_DIRECTORY "${OPENUSM_GAME_ICON}")
        message(FATAL_ERROR "OPENUSM_GAME_ICON file not found: ${OPENUSM_GAME_ICON}")
      endif()
      enable_language(RC)
      configure_file("${OPENUSM_GAME_ICON}" "${CMAKE_CURRENT_BINARY_DIR}/USMProject.ico" COPYONLY)
      set(icon_rc "${CMAKE_CURRENT_BINARY_DIR}/USMProject.rc")
      file(GENERATE OUTPUT "${icon_rc}" CONTENT "101 ICON \"${CMAKE_CURRENT_BINARY_DIR}/USMProject.ico\"\n")
      set_source_files_properties("${icon_rc}" PROPERTIES OBJECT_DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/USMProject.ico")
      foreach(tool IN ITEMS asset_viewer_win32 pack_model pack_texture)
        if(TARGET ${tool})
          target_sources(${tool} PRIVATE "${icon_rc}")
        endif()
      endforeach()
    endif()
    if(OPENUSM_VULKAN)
      enable_language(C)
      find_path(OPENUSM_VULKAN_HEADERS vulkan/vulkan.h
        HINTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/vulkan" "$ENV{VULKAN_SDK}/Include")
      find_path(OPENUSM_VOLK_DIR volk.c HINTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/volk" "$ENV{VULKAN_SDK}/Include/volk")
      find_program(OPENUSM_GLSLANG glslangValidator HINTS "$ENV{VULKAN_SDK}/Bin")
      if(NOT OPENUSM_VULKAN_HEADERS OR NOT OPENUSM_VOLK_DIR)
        message(FATAL_ERROR "OPENUSM_VULKAN needs Vulkan headers and Volk sources")
      endif()
      # Without the shader compiler, the shaders that come already translated
      # serve as long as nobody changed them (scripts/shaders.sh makes them).
      # They start with the SHA-256 of the list "file hash" of what they use.
      function(usmproject_ready_shader folder name header)
        set(list)
        foreach(source ${ARGN})
          file(SHA256 "${source}" hash)
          string(APPEND list "${hash}\n")
        endforeach()
        string(SHA256 wanted "${list}")
        set(ready "${CMAKE_CURRENT_SOURCE_DIR}/tools/shaders/${folder}/${name}.h")
        set(first)
        if(EXISTS "${ready}")
          file(STRINGS "${ready}" first LIMIT_COUNT 1)
        endif()
        if(NOT first STREQUAL "// openusm shader ${wanted}")
          message(FATAL_ERROR "The shader ${name} has no translation up to date: install glslangValidator or run scripts/shaders.sh")
        endif()
        configure_file("${ready}" "${header}" COPYONLY)
      endfunction()
      add_library(USMProject_volk STATIC "${OPENUSM_VOLK_DIR}/volk.c")
      target_include_directories(USMProject_volk SYSTEM PUBLIC "${OPENUSM_VOLK_DIR}" "${OPENUSM_VULKAN_HEADERS}")
      target_compile_definitions(USMProject_volk PRIVATE VK_USE_PLATFORM_WIN32_KHR NOMINMAX=)
      set(shader_headers)
      foreach(stage vert frag)
        set(source "${CMAKE_CURRENT_SOURCE_DIR}/tools/shaders/viewport.${stage}")
        set(header "${CMAKE_CURRENT_BINARY_DIR}/viewport_${stage}.h")
        list(APPEND shader_headers "${header}")
        if(NOT OPENUSM_GLSLANG)
          usmproject_ready_shader(compiled "viewport_${stage}" "${header}" "${source}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/shaders/comic.glsl")
          continue()
        endif()
        add_custom_command(OUTPUT "${header}"
          COMMAND "${OPENUSM_GLSLANG}" -V --target-env vulkan1.0 --vn "viewport_${stage}" -o "${header}" "${source}"
          DEPENDS "${source}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/shaders/comic.glsl" VERBATIM)
      endforeach()
      # The remastered picture: name=file[:define]
      set(enhanced_shaders)
      if(OPENUSM_REMASTER)
        set(enhanced_shaders full_vert=full.vert world_vert=world.vert world_frag=world.frag stain_frag=world.frag:DECAL
              effect_frag=effect.frag cube_frag=cube.frag rays_frag=rays.frag rays_frag_rays=rays.frag:RAYS
              light_frag=light.frag light_frag_rays=light.frag:RAYS fog_frag=fog.frag fog_frag_rays=fog.frag:RAYS
              blur_frag=blur.frag copy_frag=copy.frag temporal_frag=temporal.frag bloom_frag=bloom.frag
              final_frag=final.frag rain_frag=rain.frag hdr_frag=hdr.frag detail_comp=detail.comp)
      endif()
      foreach(entry ${enhanced_shaders})
        string(REGEX MATCH "^([a-z_]+)=([a-z.]+):?([A-Z]*)$" matched "${entry}")
        set(name "enh_${CMAKE_MATCH_1}")
        set(define)
        if(CMAKE_MATCH_3)
          set(define "-D${CMAKE_MATCH_3}")
        endif()
        set(folder "${CMAKE_CURRENT_SOURCE_DIR}/tools/shaders/enhanced")
        set(source "${folder}/${CMAKE_MATCH_2}")
        set(header "${CMAKE_CURRENT_BINARY_DIR}/${name}.h")
        list(APPEND shader_headers "${header}")
        if(NOT OPENUSM_GLSLANG)
          usmproject_ready_shader(compiled_remaster "${name}" "${header}" "${source}" "${folder}/lighting_passes.glsl" "${folder}/common.glsl"
            "${folder}/material.glsl" "${folder}/seen.glsl" "${folder}/beams.glsl" "${folder}/../comic.glsl")
          continue()
        endif()
        add_custom_command(OUTPUT "${header}"
          COMMAND "${OPENUSM_GLSLANG}" -V --target-env vulkan1.2 ${define} --vn "${name}" -o "${header}" "${source}"
          DEPENDS "${folder}/lighting_passes.glsl" # shader include
                  "${source}" "${folder}/common.glsl" "${folder}/material.glsl" "${folder}/seen.glsl" "${folder}/beams.glsl"
                  "${folder}/../comic.glsl" VERBATIM)
      endforeach()
      target_sources(asset_viewer_win32 PRIVATE tools/vulkan_viewport.cpp ${shader_headers})
      target_compile_definitions(asset_viewer_win32 PRIVATE OPENUSM_HAS_VULKAN)
      target_include_directories(asset_viewer_win32 PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
      target_link_libraries(asset_viewer_win32 PRIVATE USMProject_volk)
    endif()
  endif()
  # [linux-port] Native Linux game: the Win32 viewer sources compiled against
  # the SDL2 shim in ../port/linux (MinGW declarations + winshim.cpp), SDL2
  # audio behind the existing GameAudio logic, SDL-created Vulkan surface.
  # The D3D9 renderer is never entered (Vulkan is the Linux default); its
  # code is compiled against stub declarations and Direct3DCreate9 fails.
  if(OPENUSM_LINUX_GAME)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2)
    pkg_check_modules(CAIRO REQUIRED IMPORTED_TARGET cairo) # [linux-port] Cairo GDI+ backend
    # [linux-port] FFmpeg: prefer the bundled minimal static build
    # (Bink demuxer/decoders only, LGPL) so the game does not depend on the
    # host libavcodec SONAME (61 vs 62 across distros broke loading).
    set(OPENUSM_FFMPEG_STATIC "${CMAKE_CURRENT_SOURCE_DIR}/../port/linux/ffmpeg-static")
    set(OPENUSM_FFMPEG_LIBS "")
    set(OPENUSM_FFMPEG_INCLUDE "")
    if(EXISTS "${OPENUSM_FFMPEG_STATIC}/include/libavcodec/avcodec.h")
      set(OPENUSM_FFMPEG_INCLUDE "${OPENUSM_FFMPEG_STATIC}/include")
      set(OPENUSM_FFMPEG_LIBS
        "${OPENUSM_FFMPEG_STATIC}/lib/libavformat.a"
        "${OPENUSM_FFMPEG_STATIC}/lib/libavcodec.a"
        "${OPENUSM_FFMPEG_STATIC}/lib/libswresample.a"
        "${OPENUSM_FFMPEG_STATIC}/lib/libswscale.a"
        "${OPENUSM_FFMPEG_STATIC}/lib/libavutil.a")
    else()
      pkg_check_modules(AVCODEC REQUIRED IMPORTED_TARGET libavcodec) # [linux-port] FFmpeg Bink movies (upstream movie_win32)
      pkg_check_modules(AVFORMAT REQUIRED IMPORTED_TARGET libavformat)
      pkg_check_modules(SWSCALE REQUIRED IMPORTED_TARGET libswscale)
      pkg_check_modules(SWRESAMPLE REQUIRED IMPORTED_TARGET libswresample)
      pkg_check_modules(AVUTIL REQUIRED IMPORTED_TARGET libavutil) # [linux-port] av_dict_* used by movie player
      set(OPENUSM_FFMPEG_LIBS PkgConfig::AVCODEC PkgConfig::AVFORMAT PkgConfig::SWSCALE PkgConfig::SWRESAMPLE PkgConfig::AVUTIL)
    endif()
    find_package(ZLIB REQUIRED)
    find_package(Threads REQUIRED)
    find_program(OPENUSM_LINUX_GLSLANG NAMES glslangValidator)
    if(NOT OPENUSM_LINUX_GLSLANG)
      message(FATAL_ERROR "[linux-port] OPENUSM_LINUX_GAME needs glslangValidator (glslang-tools)")
    endif()
    enable_language(C) # [linux-port] volk is C; main project is CXX-only
    add_library(usmp_volk_linux STATIC "${CMAKE_CURRENT_SOURCE_DIR}/third_party/volk/volk.c")
    target_include_directories(usmp_volk_linux SYSTEM PUBLIC
      "${CMAKE_CURRENT_SOURCE_DIR}/third_party/volk" "${CMAKE_CURRENT_SOURCE_DIR}/third_party/vulkan")
    target_compile_definitions(usmp_volk_linux PRIVATE NOMINMAX=)
    set(linux_shader_headers)
    foreach(stage vert frag)
      set(linux_shader_src "${CMAKE_CURRENT_SOURCE_DIR}/tools/shaders/viewport.${stage}")
      set(linux_shader_hdr "${CMAKE_CURRENT_BINARY_DIR}/viewport_${stage}.h")
      add_custom_command(OUTPUT "${linux_shader_hdr}"
        COMMAND "${OPENUSM_LINUX_GLSLANG}" -V --target-env vulkan1.0 --vn "viewport_${stage}" -o "${linux_shader_hdr}" "${linux_shader_src}"
        DEPENDS "${linux_shader_src}" VERBATIM)
      list(APPEND linux_shader_headers "${linux_shader_hdr}")
    endforeach()
    if(OPENUSM_REMASTER)
      set(linux_enhanced_shaders
        full_vert=full.vert world_vert=world.vert world_frag=world.frag stain_frag=world.frag:DECAL
        effect_frag=effect.frag cube_frag=cube.frag rays_frag=rays.frag rays_frag_rays=rays.frag:RAYS
        light_frag=light.frag light_frag_rays=light.frag:RAYS fog_frag=fog.frag fog_frag_rays=fog.frag:RAYS
        blur_frag=blur.frag copy_frag=copy.frag temporal_frag=temporal.frag bloom_frag=bloom.frag
        final_frag=final.frag rain_frag=rain.frag hdr_frag=hdr.frag detail_comp=detail.comp)
      foreach(entry ${linux_enhanced_shaders})
        string(REGEX MATCH "^([a-z_]+)=([a-z.]+):?([A-Z]*)$" matched "${entry}")
        set(linux_enh_name "enh_${CMAKE_MATCH_1}") # [linux-port] enhanced_shaders.h includes enh_*.h
        set(linux_enh_define)
        if(CMAKE_MATCH_3)
          set(linux_enh_define "-D${CMAKE_MATCH_3}")
        endif()
        set(linux_enh_folder "${CMAKE_CURRENT_SOURCE_DIR}/tools/shaders/enhanced")
        set(linux_enh_src "${linux_enh_folder}/${CMAKE_MATCH_2}")
        set(linux_enh_hdr "${CMAKE_CURRENT_BINARY_DIR}/${linux_enh_name}.h")
        add_custom_command(OUTPUT "${linux_enh_hdr}"
          COMMAND "${OPENUSM_LINUX_GLSLANG}" -V --target-env vulkan1.2 ${linux_enh_define} --vn "${linux_enh_name}" -o "${linux_enh_hdr}" "${linux_enh_src}"
          DEPENDS "${linux_enh_folder}/lighting_passes.glsl" "${linux_enh_src}" "${linux_enh_folder}/common.glsl" "${linux_enh_folder}/material.glsl" "${linux_enh_folder}/seen.glsl" "${linux_enh_folder}/beams.glsl" "${linux_enh_folder}/../comic.glsl" VERBATIM)
        list(APPEND linux_shader_headers "${linux_enh_hdr}")
      endforeach()
    endif()
    # [linux-port] OpenGL shaders are plain GLSL text (tools/shaders/gl/),
    # embedded as string literals; no glslang needed for this backend.
    foreach(gl_stage vert frag)
      set(gl_shader_src "${CMAKE_CURRENT_SOURCE_DIR}/tools/shaders/gl/viewport_gl.${gl_stage}")
      set(gl_shader_hdr "${CMAKE_CURRENT_BINARY_DIR}/viewport_gl_${gl_stage}.h")
      add_custom_command(OUTPUT "${gl_shader_hdr}"
        COMMAND "${CMAKE_COMMAND}" "-DINPUT=${gl_shader_src}" "-DOUTPUT=${gl_shader_hdr}"
                "-DVAR=viewport_gl_${gl_stage}_src"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/../port/linux/gen_gl_header.cmake"
        DEPENDS "${gl_shader_src}" VERBATIM)
      list(APPEND linux_shader_headers "${gl_shader_hdr}")
    endforeach()
    find_package(OpenGL REQUIRED) # [linux-port] OpenGL backend (r600g)
    add_executable(asset_viewer_linux
      tools/asset_viewer_win32.cpp tools/mods_runtime.cpp tools/collector_session.cpp
      tools/collector_video.cpp tools/ui_language.cpp tools/player_music.cpp tools/vulkan_viewport.cpp tools/opengl_viewport.cpp
      ../port/linux/winshim.cpp ../port/linux/main_linux.cpp ../port/linux/game_audio_linux.cpp
      ../port/linux/png_codec.cpp ../port/linux/gdi_stub.cpp ../port/linux/gdi_raster.cpp
      ../port/linux/controller_linux.cpp ../port/linux/movie_linux.cpp)
    if(OPENUSM_REMASTER)
      target_sources(asset_viewer_linux PRIVATE tools/remaster_ui_win32.cpp)
    endif()
    target_sources(asset_viewer_linux PRIVATE ${linux_shader_headers})
    set_target_properties(asset_viewer_linux PROPERTIES OUTPUT_NAME usmproject-game)
    target_compile_definitions(asset_viewer_linux PRIVATE
      OPENUSM_LINUX_PORT OPENUSM_HAS_VULKAN OPENUSM_HAS_OPENGL USMPROJECT_VERSION="${PROJECT_VERSION}" OPENUSM_REMASTER=$<BOOL:${OPENUSM_REMASTER}>) # [linux-port] session_report.h # [linux-port] OpenGL backend
    target_include_directories(asset_viewer_linux PRIVATE
      ${OPENUSM_FFMPEG_INCLUDE}
      "${CMAKE_CURRENT_SOURCE_DIR}/../port/linux/mingw-include"
      "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/engine"
      "${CMAKE_CURRENT_SOURCE_DIR}/tools" "${CMAKE_CURRENT_BINARY_DIR}"
      "${CMAKE_CURRENT_SOURCE_DIR}/third_party/volk" "${CMAKE_CURRENT_SOURCE_DIR}/third_party/vulkan")
    target_compile_options(asset_viewer_linux PRIVATE
      -include "${CMAKE_CURRENT_SOURCE_DIR}/../port/linux/shim_prefix.h")
    target_link_libraries(asset_viewer_linux PRIVATE USMProject_core usmp_volk_linux
      PkgConfig::SDL2 PkgConfig::CAIRO ${OPENUSM_FFMPEG_LIBS} ZLIB::ZLIB Threads::Threads ${CMAKE_DL_LIBS} OpenGL::GL) # [linux-port] Cairo+FFmpeg+OpenGL backends
  endif()
endif()

# ---------------------------------------------------------------------------
# Install
# ---------------------------------------------------------------------------
include(GNUInstallDirs)

# Ninja matches /showIncludes byte-for-byte. A localized MSVC can emit UTF-8
# while CMake decodes the probe with the Windows OEM code page.
if(MSVC AND CMAKE_GENERATOR MATCHES "^Ninja" AND CMAKE_CL_SHOWINCLUDES_PREFIX MATCHES "[^ -~]")
  set(probe_dir "${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/USMProject-includes")
  file(MAKE_DIRECTORY "${probe_dir}")
  file(WRITE "${probe_dir}/include_probe.h" "\n")
  file(WRITE "${probe_dir}/probe.cpp" "#include \"include_probe.h\"\n")
  execute_process(COMMAND "${CMAKE_CXX_COMPILER}" /nologo /Zs /showIncludes probe.cpp
                  WORKING_DIRECTORY "${probe_dir}" ENCODING NONE
                  OUTPUT_VARIABLE probe_out ERROR_VARIABLE probe_err RESULT_VARIABLE probe_status)
  if(probe_status EQUAL 0 AND "${probe_out}${probe_err}" MATCHES "([^\n\r]+:[ \t]+)[^\n\r]*include_probe[.]h")
    set(CMAKE_CL_SHOWINCLUDES_PREFIX "${CMAKE_MATCH_1}")
  endif()
endif()

# Prepare the notices for CMake installs and both Windows build paths.
set(license_dir "${CMAKE_CURRENT_BINARY_DIR}/licenses")
configure_file(../LICENSE "${license_dir}/USMProject.txt" COPYONLY)
configure_file(../modtool/LICENSE "${license_dir}/Mod-manager-MIT.txt" COPYONLY)
configure_file(third_party/volk/LICENSE.txt "${license_dir}/Volk-MIT.txt" COPYONLY)
configure_file(third_party/vulkan/LICENSE-Apache-2.0.txt "${license_dir}/Vulkan-Apache-2.0.txt" COPYONLY)
configure_file(../THIRD_PARTY_NOTICES.md "${license_dir}/THIRD_PARTY_NOTICES.md" COPYONLY)
install(DIRECTORY "${license_dir}/" DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/USMProject")

install(TARGETS USMProject_core
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})

if(OPENUSM_BUILD_TOOLS)
  install(TARGETS mash_dump pack_ls
          RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()

# Installed under include/USMProject/ so that `#include "core/log.h"` and
# `#include "format/generic_mash.h"` resolve for consumers exactly as they do
# here -- the include prefix is part of the library's interface.
install(DIRECTORY engine/
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/USMProject
        FILES_MATCHING PATTERN "*.h")

# ---------------------------------------------------------------------------
# Configuration summary
# ---------------------------------------------------------------------------
message(STATUS "")
message(STATUS "USMProject ${PROJECT_VERSION}")
message(STATUS "  build type   : ${CMAKE_BUILD_TYPE}")
message(STATUS "  C++ standard : ${CMAKE_CXX_STANDARD}")
message(STATUS "  tests        : ${OPENUSM_BUILD_TESTS}")
message(STATUS "  tools        : ${OPENUSM_BUILD_TOOLS}")
message(STATUS "  warnings     : ${OPENUSM_WARNINGS}")
message(STATUS "  Remaster     : ${OPENUSM_REMASTER}")
message(STATUS "  Vulkan viewer: ${OPENUSM_VULKAN} (optional Vulkan headers, Volk and glslang)")
message(STATUS "")

# PC amalgapak metadata: independent of serialized PCPACK vector parsing.
target_sources(USMProject_core PRIVATE engine/format/amalgapak.cpp)
if(OPENUSM_BUILD_TESTS)
  target_sources(USMProject_tests PRIVATE tests/test_amalgapak.cpp)
endif()
if(OPENUSM_BUILD_TOOLS)
  add_executable(amalgapak_verify tools/amalgapak_verify.cpp)
  target_link_libraries(amalgapak_verify PRIVATE USMProject_core)
  target_compile_options(amalgapak_verify PRIVATE ${OPENUSM_WARNINGS})
endif()

# The mod tool's animation viewer calls this library. Its source is in modtool/.
set(OPENUSM_MODTOOL_ANIM "${CMAKE_CURRENT_SOURCE_DIR}/../modtool/src/Anim/usm_anim.cpp")
if(WIN32 AND OPENUSM_BUILD_TOOLS AND EXISTS "${OPENUSM_MODTOOL_ANIM}")
  add_library(usm_anim SHARED "${OPENUSM_MODTOOL_ANIM}")
  set_target_properties(usm_anim PROPERTIES PREFIX "")
  target_link_libraries(usm_anim PRIVATE USMProject_core)
  if(MINGW)
    target_link_options(usm_anim PRIVATE -static)
  endif()
endif()
