cmake_minimum_required(VERSION 4.2)
project(ROCK_Attachment_Detach VERSION 0.1.0 LANGUAGES CXX)

set(COMMON_LIB_F4VR_PATH "" CACHE PATH "CommonLibF4VR source checkout")
if(NOT EXISTS "${COMMON_LIB_F4VR_PATH}/CommonLibF4/include/F4SE/F4SE.h")
  message(FATAL_ERROR "Set COMMON_LIB_F4VR_PATH to the local CommonLibF4VR checkout")
endif()
set(ENABLE_FALLOUT_F4 OFF CACHE BOOL "" FORCE)
set(ENABLE_FALLOUT_NG OFF CACHE BOOL "" FORCE)
set(ENABLE_FALLOUT_VR ON CACHE BOOL "" FORCE)
set(F4SE_SUPPORT_XBYAK OFF CACHE BOOL "" FORCE)
set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory("${COMMON_LIB_F4VR_PATH}/CommonLibF4" CommonLibF4 EXCLUDE_FROM_ALL)
set_property(TARGET CommonLibF4 PROPERTY INTERPROCEDURAL_OPTIMIZATION OFF)
target_compile_options(CommonLibF4 PRIVATE /wd4715)

configure_file(cmake/version.rc.in version.rc @ONLY)
set(ROCK_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../main_projects/ROCK/include" CACHE PATH "ROCK public include directory")
if(NOT EXISTS "${ROCK_INCLUDE_DIR}/ROCK/Client.h")
  message(FATAL_ERROR "ROCK_INCLUDE_DIR does not contain ROCK/Client.h: ${ROCK_INCLUDE_DIR}")
endif()
# RPS Framework's header-only saved-form references (RPS/Runtime/SavedForm.h) for the co-save.
set(RPS_FRAMEWORK_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../my_frameworks_and_sdks/RPS_Framework/include" CACHE PATH
  "RPS Framework include directory")
if(NOT EXISTS "${RPS_FRAMEWORK_INCLUDE_DIR}/RPS/Runtime/SavedForm.h")
  message(FATAL_ERROR "RPS_FRAMEWORK_INCLUDE_DIR does not contain RPS/Runtime/SavedForm.h: ${RPS_FRAMEWORK_INCLUDE_DIR}")
endif()
# RPS UI Framework draws the part label and slot marker; it is bound at runtime and
# the addon works without it. Its panels are drawn with Dear ImGui: this copy only
# issues calls into the context RPS UI owns, so it is built with RPS UI's shared
# configuration and no renderer backend.
set(RPSUI_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../../ui_mods/RPS_UI_Framework/include" CACHE PATH
  "RPS UI Framework public header directory")
if(NOT EXISTS "${RPSUI_INCLUDE_DIR}/RPS_UI_Framework/PassivePanel.h")
  message(FATAL_ERROR "RPSUI_INCLUDE_DIR does not contain RPS_UI_Framework/PassivePanel.h: ${RPSUI_INCLUDE_DIR}")
endif()
set(IMGUI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../../devtools/imgui" CACHE PATH
  "Dear ImGui sources, the revision RPS UI Framework names")
if(NOT EXISTS "${IMGUI_DIR}/imgui.cpp")
  message(FATAL_ERROR "IMGUI_DIR does not contain imgui.cpp: ${IMGUI_DIR}")
endif()
add_library(attachment_imgui STATIC "${IMGUI_DIR}/imgui.cpp" "${IMGUI_DIR}/imgui_draw.cpp"
  "${IMGUI_DIR}/imgui_tables.cpp" "${IMGUI_DIR}/imgui_widgets.cpp")
target_include_directories(attachment_imgui PUBLIC "${IMGUI_DIR}" "${RPSUI_INCLUDE_DIR}")
target_compile_features(attachment_imgui PUBLIC cxx_std_23)
target_compile_definitions(attachment_imgui PUBLIC IMGUI_USER_CONFIG="RPS_UI_Framework/ImGuiBuild.h")

add_library(ROCK_Attachment_Detach SHARED src/Plugin.cpp src/AttachmentDetach.cpp src/NativeMods.cpp
  src/PartPresentation.cpp "${CMAKE_CURRENT_BINARY_DIR}/version.rc")
target_include_directories(ROCK_Attachment_Detach PRIVATE "${ROCK_INCLUDE_DIR}" "${RPS_FRAMEWORK_INCLUDE_DIR}" src)
target_compile_features(ROCK_Attachment_Detach PRIVATE cxx_std_23)
target_compile_definitions(ROCK_Attachment_Detach PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX NOMMNOSOUND UNICODE _UNICODE)
target_compile_options(ROCK_Attachment_Detach PRIVATE /W4 /wd4715 /utf-8 /Zi /permissive-)
target_link_options(ROCK_Attachment_Detach PRIVATE /DEBUG:FULL)
target_link_libraries(ROCK_Attachment_Detach PRIVATE CommonLibF4::CommonLibF4 attachment_imgui shell32.lib)
target_precompile_headers(ROCK_Attachment_Detach PRIVATE src/PCH.h)

# Tests: add executables whose target names contain "Tests" and register them with add_test.
# Keep a test only when it guards a real contract (see the master instructions).
enable_testing()

option(POST_BUILD_COPY_PLUGIN "Deploy only this DLL and PDB" OFF)
set(COPY_PLUGIN_BASE_PATH "" CACHE PATH "MO2 mod root for this plugin")
if(POST_BUILD_COPY_PLUGIN)
  if(COPY_PLUGIN_BASE_PATH STREQUAL "")
    message(FATAL_ERROR "COPY_PLUGIN_BASE_PATH is required for deployment")
  endif()
  add_custom_command(TARGET ROCK_Attachment_Detach POST_BUILD
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${COPY_PLUGIN_BASE_PATH}/F4SE/Plugins"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_FILE:ROCK_Attachment_Detach>" "${COPY_PLUGIN_BASE_PATH}/F4SE/Plugins/"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "$<TARGET_PDB_FILE:ROCK_Attachment_Detach>" "${COPY_PLUGIN_BASE_PATH}/F4SE/Plugins/"
    COMMENT "Deploying ROCK_Attachment_Detach DLL and PDB")
endif()

# Tests share build-fast but stay out of the default build, so building and deploying the
# plugin never compiles them. Build them with `--target build_tests`, then run ctest.
function(fo4dev_collect_targets directory result)
  get_property(targets DIRECTORY "${directory}" PROPERTY BUILDSYSTEM_TARGETS)
  get_property(children DIRECTORY "${directory}" PROPERTY SUBDIRECTORIES)
  foreach(child IN LISTS children)
    cmake_path(IS_PREFIX CMAKE_SOURCE_DIR "${child}" NORMALIZE child_is_ours)
    if(child_is_ours)
      fo4dev_collect_targets("${child}" child_targets)
      list(APPEND targets ${child_targets})
    endif()
  endforeach()
  set(${result} ${targets} PARENT_SCOPE)
endfunction()
fo4dev_collect_targets("${CMAKE_SOURCE_DIR}" fo4dev_targets)
add_custom_target(build_tests)
foreach(fo4dev_target IN LISTS fo4dev_targets)
  get_target_property(fo4dev_target_type ${fo4dev_target} TYPE)
  string(TOLOWER "${fo4dev_target}" fo4dev_target_name)
  if(fo4dev_target_name MATCHES "test" AND fo4dev_target_type MATCHES "^(EXECUTABLE|STATIC_LIBRARY|OBJECT_LIBRARY)$")
    set_target_properties(${fo4dev_target} PROPERTIES EXCLUDE_FROM_ALL TRUE)
    if(fo4dev_target_type STREQUAL "EXECUTABLE")
      add_dependencies(build_tests ${fo4dev_target})
    endif()
  endif()
endforeach()
