cmake_minimum_required(VERSION 3.25)
project(Realmheart VERSION 0.8.0 LANGUAGES C CXX)

# Refuse to reuse a build tree that was generated from a different source
# directory. Compiled-in paths (asset/style directories, plugin locations, etc.)
# are derived from CMAKE_SOURCE_DIR at configure time and become wrong when the
# repo is moved or copied without a clean configure — the result is the cryptic
# "paths from another checkout" failure reported on fresh accounts. Auto-deletion of a
# build tree would be unfriendly, so we detect and explain instead.
get_filename_component(_rh_current_source_dir "${CMAKE_CURRENT_SOURCE_DIR}" ABSOLUTE)
if(EXISTS "${CMAKE_BINARY_DIR}/CMakeCache.txt")
    file(READ "${CMAKE_BINARY_DIR}/CMakeCache.txt" _rh_cache)
    # CMake's MATCH regex doesn't reliably anchor on \n across versions, so we
    # split the cache into lines and search for the exact key prefix.
    string(REPLACE "\n" ";" _rh_lines "${_rh_cache}")
    set(_rh_cached_source "")
    foreach(_rh_line IN LISTS _rh_lines)
        if(_rh_line MATCHES "^CMAKE_HOME_DIRECTORY:INTERNAL=(.+)$")
            set(_rh_cached_source "${CMAKE_MATCH_1}")
            break()
        endif()
    endforeach()
    if(_rh_cached_source AND NOT _rh_cached_source STREQUAL _rh_current_source_dir)
        message(FATAL_ERROR
            "Realmheart: this build tree was generated from\n"
            "  ${_rh_cached_source}\n"
            "but is being reconfigured from\n"
            "  ${_rh_current_source_dir}\n"
            "Path-bearing compile definitions would silently point at the old location.\n"
            "Reconfigure with a fresh build tree:\n"
            "    rm -rf <build-dir> && cmake -S . -B <build-dir> -G Ninja ..."
        )
    endif()
endif()
unset(_rh_current_source_dir)
unset(_rh_cache)
unset(_rh_lines)
unset(_rh_line)
unset(_rh_cached_source)

include(GNUInstallDirs)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(REALMHEART_WARNINGS_AS_ERRORS "Treat warnings as errors" OFF)
option(REALMHEART_ENABLE_NATIVE_WALLPAPER "Build the Wayland/EGL wallpaper renderer when dependencies are available" ON)
option(REALMHEART_ENABLE_LIVE_WALLPAPER "Build video/live wallpaper support when the FFmpeg development libraries are available" ON)
option(REALMHEART_BUILD_HYPRLAND_PLUGIN "Build the optional Realmheart FX Hyprland plugin when matching headers are available" ON)
option(REALMHEART_ENABLE_SCREENSHOT "Build the optional Wayland/OpenCV screenshot tools" ON)
option(REALMHEART_EVENTD_AUTOSTART "Install/enable/restart the user Event Surface daemon after relinking it" ON)
option(REALMHEART_REGISTER_LIVE_COMPOSITOR_TESTS "Register compositor lifecycle probes against an explicitly isolated Wayland display" OFF)
set(REALMHEART_ISOLATED_WAYLAND_DISPLAY "" CACHE STRING "Wayland display/socket reserved for Realmheart lifecycle tests")
set(REALMHEART_WLR_LAYER_SHELL_XML "" CACHE FILEPATH "Path to wlr-layer-shell-unstable-v1.xml")
set(REALMHEART_FX_BUILD_ID "unmanaged" CACHE STRING "Per-build Realmheart FX identity used for live activation attestation")
set(REALMHEART_FX_HYPRLAND_COMMIT "" CACHE STRING "Hyprland commit Realmheart FX was approved/built against")
set(REALMHEART_FX_HYPRLAND_ABI "" CACHE STRING "Hyprland ABI hash Realmheart FX was approved/built against")
set(REALMHEART_FX_PLUGIN_PATH "${CMAKE_INSTALL_FULL_LIBDIR}/realmheart/realmheart-fx.so" CACHE FILEPATH "Canonical installed Realmheart FX plugin path")

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
pkg_check_modules(GIO REQUIRED IMPORTED_TARGET gio-2.0)
pkg_check_modules(GTK4 REQUIRED IMPORTED_TARGET gtk4>=4.12)
pkg_check_modules(EPOXY REQUIRED IMPORTED_TARGET epoxy)
pkg_check_modules(GLESV2 QUIET IMPORTED_TARGET glesv2)
pkg_check_modules(GTK4_LAYER_SHELL REQUIRED IMPORTED_TARGET gtk4-layer-shell-0)
pkg_check_modules(GDK_PIXBUF REQUIRED IMPORTED_TARGET gdk-pixbuf-2.0)
pkg_check_modules(JPEG REQUIRED IMPORTED_TARGET libjpeg)
pkg_check_modules(HYPRLAND QUIET IMPORTED_TARGET hyprland)
# Optional WebRTC AEC/NS/AGC for live capture (echo cancellation on the
# built-in speaker+mic route). Off unless the library is present AND the
# option is on; builds without it are unchanged.
pkg_check_modules(WEAUDIO_APM QUIET IMPORTED_TARGET webrtc-audio-processing-1)
option(REALMHEART_ENABLE_WEAUDIO_AEC "Enable WebRTC AEC/NS for live capture when available"
       ${WEAUDIO_APM_FOUND})
pkg_check_modules(SQLITE3 REQUIRED IMPORTED_TARGET sqlite3)

set(REALMHEART_WARNING_FLAGS
    -Wall -Wextra -Wpedantic
    $<$<BOOL:${REALMHEART_WARNINGS_AS_ERRORS}>:-Werror>
)

set(REALMHEART_RUNTIME_SOURCES
    src/core/Command.cpp
    src/core/Diagnostics.cpp
    src/core/DoctorActions.cpp
    src/core/DoctorBoot.cpp
    src/core/ModuleRegistry.cpp
    src/core/ShellCommand.cpp
    src/core/ShellControl.cpp
    src/services/Audio.cpp
    src/services/AudioStreams.cpp
    src/services/AudioMonitor.cpp
    src/services/Bluetooth.cpp
    src/services/Brightness.cpp
    src/services/GameMode.cpp
    src/services/HyprlandWorkspaces.cpp
    src/services/KeepAwake.cpp
    src/services/NightLight.cpp
    src/services/NotificationDaemon.cpp
    src/services/NotificationServer.cpp
    src/services/Notifications.cpp
    src/services/PowerProfiles.cpp
    src/services/ScopeModules.cpp
    src/services/RightSidebarServices.cpp
    src/services/Wifi.cpp
    src/services/UtilityManager.cpp
    src/services/WallpaperService.cpp
    src/services/WallpaperRotationSettings.cpp
    src/services/WallpaperLibraryIndex.cpp
    src/services/WallpaperDiscovery.cpp
    src/services/WallpaperRotator.cpp
    src/services/SessionManager.cpp
    src/services/BatteryService.cpp
    src/services/MediaService.cpp
    src/services/ThemeService.cpp
    src/services/MatugenParser.cpp
    src/services/WallpaperPosterCache.cpp
)



if(REALMHEART_BUILD_HYPRLAND_PLUGIN AND HYPRLAND_FOUND AND GLESV2_FOUND)
    add_library(realmheart_fx MODULE
        plugins/realmheart-fx/Plugin.cpp
        plugins/realmheart-fx/RealmheartEffectPassElement.cpp
        plugins/realmheart-fx/WindowEffectConfig.cpp
        plugins/realmheart-fx/WindowEffectPolicy.cpp
        plugins/realmheart-fx/WindowEffectRegistry.cpp
    )
    set_target_properties(realmheart_fx PROPERTIES
        PREFIX ""
        OUTPUT_NAME "realmheart-fx"
        CXX_STANDARD 26
        CXX_STANDARD_REQUIRED ON
    )
    target_compile_definitions(realmheart_fx PRIVATE
        REALMHEART_WINDOW_EFFECT_ASSET_DIR="${CMAKE_SOURCE_DIR}/effects/windows"
        REALMHEART_INSTALL_WINDOW_EFFECT_DIR="${CMAKE_INSTALL_FULL_DATADIR}/realmheart/effects/windows"
        REALMHEART_FX_BUILD_ID="${REALMHEART_FX_BUILD_ID}"
        REALMHEART_FX_EXPECTED_HYPRLAND_COMMIT="${REALMHEART_FX_HYPRLAND_COMMIT}"
        REALMHEART_FX_EXPECTED_HYPRLAND_ABI="${REALMHEART_FX_HYPRLAND_ABI}"
        REALMHEART_FX_REALMHEART_VERSION="${PROJECT_VERSION}"
    )
    target_compile_options(realmheart_fx PRIVATE ${REALMHEART_WARNING_FLAGS})
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        target_compile_options(realmheart_fx PRIVATE -fno-gnu-unique)
    endif()
    target_link_libraries(realmheart_fx PRIVATE
        PkgConfig::HYPRLAND
        PkgConfig::GLESV2
    )
else()
    message(STATUS "Realmheart FX plugin disabled: matching Hyprland or GLES development files were not found")
endif()

add_executable(realmheart_gl_probe
    tools/effects/GlAreaProbe.cpp
)
set_target_properties(realmheart_gl_probe PROPERTIES
    OUTPUT_NAME "realmheart-gl-probe"
)
target_compile_options(realmheart_gl_probe PRIVATE ${REALMHEART_WARNING_FLAGS})
target_compile_definitions(realmheart_gl_probe PRIVATE
    REALMHEART_SOURCE_WINDOW_EFFECT_DIR="${CMAKE_SOURCE_DIR}/effects/windows"
)
target_link_libraries(realmheart_gl_probe PRIVATE
    PkgConfig::GTK4
    PkgConfig::GTK4_LAYER_SHELL
    PkgConfig::EPOXY
)

add_library(realmheart_event_core STATIC
    src/events/EventTypes.cpp
    src/events/EventProtocol.cpp
    src/events/EventTransport.cpp
    src/events/EventClient.cpp
    src/events/EventStore.cpp
    src/events/EventPersistence.cpp
)
target_include_directories(realmheart_event_core PUBLIC src third_party)
target_compile_options(realmheart_event_core PRIVATE ${REALMHEART_WARNING_FLAGS})
target_link_libraries(realmheart_event_core PUBLIC Threads::Threads PkgConfig::SQLITE3)

add_executable(realmheart_eventd
    src/eventd/main.cpp
    src/eventd/EventDaemonServer.cpp
    src/eventd/RateLimiter.cpp
    src/eventd/FallbackNotifier.cpp
)
set_target_properties(realmheart_eventd PROPERTIES OUTPUT_NAME "realmheart-eventd")
target_include_directories(realmheart_eventd PRIVATE src third_party)
target_compile_options(realmheart_eventd PRIVATE ${REALMHEART_WARNING_FLAGS})
target_compile_definitions(realmheart_eventd PRIVATE REALMHEART_VERSION="${PROJECT_VERSION}")
target_link_libraries(realmheart_eventd PRIVATE realmheart_event_core Threads::Threads)

if(REALMHEART_EVENTD_AUTOSTART)
    find_program(REALMHEART_BASH_EXECUTABLE bash)
    if(REALMHEART_BASH_EXECUTABLE)
        add_custom_command(
            TARGET realmheart_eventd POST_BUILD
            COMMAND "${REALMHEART_BASH_EXECUTABLE}"
                "${CMAKE_SOURCE_DIR}/tools/realmheart-eventd-autostart.sh"
                "$<TARGET_FILE:realmheart_eventd>"
            COMMENT "Realmheart: refreshing realmheart-eventd user service"
            VERBATIM
        )
    else()
        message(WARNING "Realmheart Event Surface: bash not found; automatic eventd service setup is disabled")
    endif()
endif()

add_executable(realmheart_event_cli
    src/event-cli/main.cpp
)
set_target_properties(realmheart_event_cli PROPERTIES OUTPUT_NAME "realmheart-event")
target_include_directories(realmheart_event_cli PRIVATE src third_party)
target_compile_options(realmheart_event_cli PRIVATE ${REALMHEART_WARNING_FLAGS})
target_compile_definitions(realmheart_event_cli PRIVATE REALMHEART_VERSION="${PROJECT_VERSION}")
target_link_libraries(realmheart_event_cli PRIVATE realmheart_event_core Threads::Threads)

add_executable(realmheart
    src/main.cpp
    ${REALMHEART_RUNTIME_SOURCES}
)
target_include_directories(realmheart PRIVATE src third_party)
target_compile_definitions(realmheart PRIVATE REALMHEART_VERSION="${PROJECT_VERSION}")
target_compile_options(realmheart PRIVATE ${REALMHEART_WARNING_FLAGS})

add_library(realmheart_ui STATIC
    src/core/DisplayTier.cpp
    src/core/MonitorContext.cpp
    src/core/TaskExecutor.cpp
    src/effects/core/EffectFrame.cpp
    src/effects/core/EffectRegistry.cpp
    src/effects/core/ShaderPlayback.cpp
    src/effects/core/ShaderSource.cpp
    src/effects/core/TransitionTimeline.cpp
    src/effects/shell/ShellEffectView.cpp
    src/effects/shell/ShellShaderRenderer.cpp
    src/animation/character/CharacterAnimator.cpp
    src/animation/character/CharacterExpressionAnimator.cpp
    src/animation/character/CharacterHairMode.cpp
    src/animation/character/CharacterQualityPreset.cpp
    src/animation/character/CharacterManifest.cpp
    src/animation/layered/DirectionalStripMesh.cpp
    src/animation/layered/FlowWarp.cpp
    src/animation/layered/SpringMotion.cpp
    src/animation/character/HairFlowWarp.cpp
    src/animation/character/HairMesh.cpp
    src/animation/character/CharacterCompositor.cpp
    src/services/HyprlandEventMonitor.cpp
    src/services/HyprlandApplicationMonitor.cpp
    src/services/HyprlandSession.cpp
    src/ui/AssetResolver.cpp
    src/ui/ResolutionDiagnostics.cpp
    src/ui/ImageFileFilters.cpp
    src/ui/GtkApp.cpp
    src/ui/ThemeStyles.cpp
    src/ui/styles/CssModuleLoader.cpp
    src/ui/LayerSurface.cpp
    src/ui/MonitorResolver.cpp
    src/ui/wallpaper/WallpaperBackend.cpp
    src/ui/wallpaper/WallpaperSurface.cpp
    src/ui/wallpaper/GtkWallpaperBackend.cpp
    src/ui/wallpaper/NativeWallpaperBackend.cpp
    src/ui/wallpaper/WallpaperController.cpp
    src/ui/wallpaper/WallpaperStartupPlan.cpp
    src/ui/wallpaper/WallpaperTransaction.cpp
    src/ui/ShellApp.cpp
    src/ui/bar/VerticalBar.cpp
    src/ui/bar/VerticalBarModel.cpp
    src/ui/bar/MediaArtLoader.cpp
    src/ui/bar/WorkspaceWindowTracker.cpp
    src/ui/bar/widgets/BarBackdrop.cpp
    src/ui/bar/widgets/BarIconButton.cpp
    src/ui/bar/widgets/ThemedSvgIcon.cpp
    src/ui/bar/widgets/SlideClip.cpp
    src/ui/bar/widgets/ClockWidget.cpp
    src/ui/bar/widgets/WorkspaceRune.cpp
    src/ui/bar/widgets/MediaWidget.cpp
    src/ui/bar/widgets/SystemMonitorWidget.cpp
    src/ui/bar/widgets/BatteryWidget.cpp
    src/services/SystemMonitorService.cpp
    src/services/ConnectivityMonitor.cpp
    src/ui/sidebar/VerticalRevealClip.cpp
    src/ui/sidebar/ConnectivityPanel.cpp
    src/ui/sidebar/NightLightPanel.cpp
    src/ui/sidebar/AudioStreamsPanel.cpp
    src/ui/sidebar/RightSidebar.cpp
    src/ui/sidebar/SidebarPreferences.cpp
    src/ui/sidebar/SidebarGeometry.cpp
    src/ui/sidebar/SidebarFrame.cpp
    src/ui/NotificationToast.cpp
    src/ui/events/EventSurface.cpp
    src/ui/events/EventRevealClip.cpp
    src/ui/events/EventSurfaceGeometry.cpp
    src/ui/NowPlayingOverlay.cpp
    src/ui/OSDOverlay.cpp
    src/ui/lockscreen/AuthPam.cpp
    src/ui/lockscreen/LockSurface.cpp
    src/ui/lockscreen/ScalesRenderer.cpp
    src/ui/lockscreen/ScalesStateMachine.cpp
    src/ui/lockscreen/ShaderManager.cpp
    src/ui/powermenu/PowerMenuConfirmation.cpp
    src/ui/powermenu/PowerMenuControls.cpp
    src/ui/powermenu/PowerMenuLayout.cpp
    src/ui/powermenu/PowerMenuVideoState.cpp
    src/ui/powermenu/PowerMenuProcess.cpp
    src/mana_core/WallpaperLibrary.cpp
    src/mana_core/ThumbnailCache.cpp
    src/mana_core/ManaCoresSelector.cpp
    src/mana_core/ManaCoresLayout.cpp
    src/ui/powermenu/animation/PowerMenuRippleRenderer.cpp
    src/ui/powermenu/PowerMenuScene.cpp
    src/ui/powermenu/PowerMenuOverlay.cpp
    src/ui/workspace/WorkspaceOverviewModel.cpp
    src/ui/workspace/WorkspaceOverviewAssets.cpp
    src/ui/workspace/WorkspaceOverviewOverlay.cpp
    src/ui/workspace/animation/WorkspaceMorphDiagnostics.cpp
    src/ui/workspace/animation/WorkspaceMorphFrontier.cpp
    src/ui/workspace/animation/WorkspaceMorphModel.cpp
    src/ui/workspace/animation/WorkspaceMorphPresentation.cpp
    src/ui/workspace/animation/WorkspaceMorphRendererState.cpp
    src/ui/workspace/animation/WorkspaceMorphShaderData.cpp
    src/ui/workspace/animation/WorkspaceOverviewMorphRenderer.cpp
    src/ui/launcher/LauncherGeometry.cpp
    src/ui/launcher/LauncherOverlay.cpp
    src/ui/launcher/CommandReceiptOverlay.cpp
    src/services/LauncherService.cpp
    src/services/NotesService.cpp
    src/services/companion/BehaviourCore.cpp
    src/services/companion/CursorEvader.cpp
    src/services/companion/ReflexMatcher.cpp
    src/services/companion/GatewayProtocol.cpp
    src/services/companion/PanelDocument.cpp
    src/services/companion/SessionBridge.cpp
    src/services/companion/VoiceConfig.cpp
    src/services/companion/VoiceEngines.cpp
    src/services/companion/VoiceSetup.cpp
    src/services/companion/VoiceVad.cpp
    src/services/companion/VoiceCapture.cpp
    src/services/companion/WakeSpotter.cpp
    src/services/companion/LiveMemoryStore.cpp
    src/services/companion/GeminiLiveClient.cpp
    src/services/companion/LiveSessionController.cpp
    src/services/companion/LiveSummaryService.cpp
    src/services/companion/LiveProfileService.cpp
    src/ui/companion/CompanionAnnotation.cpp
    src/ui/companion/CompanionPanel.cpp
    src/ui/companion/CompanionWidget.cpp
    src/ui/NotesGeometry.cpp
    src/ui/NotesOverlay.cpp
    src/ui/components/LabelWidget.cpp
    src/ui/components/ToggleWidget.cpp
    src/ui/components/SliderWidget.cpp
    src/ui/components/ButtonWidget.cpp
    src/ui/components/NotificationWidget.cpp
)
target_include_directories(realmheart_ui PRIVATE src third_party)
target_compile_definitions(realmheart_ui PRIVATE
    REALMHEART_INSTALL_ASSET_DIR="${CMAKE_INSTALL_FULL_DATADIR}/realmheart/assets"
    REALMHEART_SOURCE_ASSET_DIR="${CMAKE_SOURCE_DIR}/assets"
    REALMHEART_INSTALL_STYLE_DIR="${CMAKE_INSTALL_FULL_DATADIR}/realmheart/styles"
    REALMHEART_SOURCE_STYLE_DIR="${CMAKE_SOURCE_DIR}/styles"
    REALMHEART_INSTALL_EFFECT_DIR="${CMAKE_INSTALL_FULL_DATADIR}/realmheart/effects"
    REALMHEART_SOURCE_EFFECT_DIR="${CMAKE_SOURCE_DIR}/effects"
    REALMHEART_AUTH_HELPER_PATH="${CMAKE_INSTALL_FULL_LIBEXECDIR}/realmheart/realmheart-auth-helper"
    REALMHEART_AUTH_HELPER_RELATIVE_PATH="${CMAKE_INSTALL_LIBEXECDIR}/realmheart/realmheart-auth-helper"
)
target_compile_options(realmheart_ui PRIVATE ${REALMHEART_WARNING_FLAGS})
target_link_libraries(realmheart_ui PRIVATE
    realmheart_event_core
    PkgConfig::GIO
    PkgConfig::GTK4
    PkgConfig::GTK4_LAYER_SHELL
    PkgConfig::GDK_PIXBUF
    PkgConfig::JPEG
    PkgConfig::EPOXY
    Threads::Threads
)
if(REALMHEART_ENABLE_WEAUDIO_AEC AND WEAUDIO_APM_FOUND)
    target_link_libraries(realmheart_ui PRIVATE PkgConfig::WEAUDIO_APM)
    target_compile_definitions(realmheart_ui PRIVATE REALMHEART_HAVE_WEAUDIO_AEC)
    message(STATUS "Realmheart: WebRTC AEC/NS for live capture ENABLED")
else()
    message(STATUS "Realmheart: WebRTC AEC/NS for live capture disabled (library or option off)")
endif()

target_link_libraries(realmheart PRIVATE
    realmheart_ui
    PkgConfig::GIO
    Threads::Threads
)

# Standalone screenshot surface. Kept separate from the main shell while the
# replacement screenshot interaction stack is developed and compositor-tested.
if(REALMHEART_ENABLE_SCREENSHOT)
pkg_check_modules(REALMHEART_SCREENSHOT_WAYLAND REQUIRED IMPORTED_TARGET wayland-client)
pkg_check_modules(REALMHEART_SCREENSHOT_WLR_PROTOCOLS REQUIRED wlr-protocols)
pkg_get_variable(REALMHEART_SCREENSHOT_WLR_DATADIR wlr-protocols pkgdatadir)
find_program(REALMHEART_WAYLAND_SCANNER NAMES wayland-scanner REQUIRED)
set(REALMHEART_WLR_SCREENCOPY_XML
    "${REALMHEART_SCREENSHOT_WLR_DATADIR}/unstable/wlr-screencopy-unstable-v1.xml"
)
if(NOT EXISTS "${REALMHEART_WLR_SCREENCOPY_XML}")
    message(FATAL_ERROR
        "Realmheart screenshot: wlr-screencopy-unstable-v1.xml was not found in "
        "${REALMHEART_SCREENSHOT_WLR_DATADIR}"
    )
endif()

set(REALMHEART_SCREENSHOT_PROTOCOL_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated/screenshot")
set(REALMHEART_SCREENSHOT_PROTOCOL_HEADER
    "${REALMHEART_SCREENSHOT_PROTOCOL_DIR}/wlr-screencopy-unstable-v1-client-protocol.h"
)
set(REALMHEART_SCREENSHOT_PROTOCOL_CODE
    "${REALMHEART_SCREENSHOT_PROTOCOL_DIR}/wlr-screencopy-unstable-v1-protocol.c"
)
add_custom_command(
    OUTPUT
        "${REALMHEART_SCREENSHOT_PROTOCOL_HEADER}"
        "${REALMHEART_SCREENSHOT_PROTOCOL_CODE}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${REALMHEART_SCREENSHOT_PROTOCOL_DIR}"
    COMMAND "${REALMHEART_WAYLAND_SCANNER}" client-header
        "${REALMHEART_WLR_SCREENCOPY_XML}"
        "${REALMHEART_SCREENSHOT_PROTOCOL_HEADER}"
    COMMAND "${REALMHEART_WAYLAND_SCANNER}" private-code
        "${REALMHEART_WLR_SCREENCOPY_XML}"
        "${REALMHEART_SCREENSHOT_PROTOCOL_CODE}"
    DEPENDS "${REALMHEART_WLR_SCREENCOPY_XML}"
    VERBATIM
)
add_custom_target(realmheart_screenshot_protocol
    DEPENDS
        "${REALMHEART_SCREENSHOT_PROTOCOL_HEADER}"
        "${REALMHEART_SCREENSHOT_PROTOCOL_CODE}"
)

find_package(OpenCV REQUIRED COMPONENTS core imgproc ximgproc)

add_executable(realmheart_screenshot_regions
    src/screenshot/RegionWorker.cpp
)
set_target_properties(realmheart_screenshot_regions PROPERTIES
    OUTPUT_NAME "realmheart-screenshot-regions"
)
target_include_directories(realmheart_screenshot_regions PRIVATE
    ${OpenCV_INCLUDE_DIRS}
)
target_compile_options(realmheart_screenshot_regions PRIVATE ${REALMHEART_WARNING_FLAGS})
target_compile_definitions(realmheart_screenshot_regions PRIVATE REALMHEART_VERSION="${PROJECT_VERSION}")
target_link_libraries(realmheart_screenshot_regions PRIVATE
    ${OpenCV_LIBS}
)

add_executable(realmheart_screenshot
    src/screenshot/main.cpp
    src/screenshot/MonitorResolver.cpp
    src/screenshot/WaylandScreencopy.cpp
    src/screenshot/ScreenshotOverlay.cpp
    src/screenshot/ClipboardExporter.cpp
    src/screenshot/OcrEngine.cpp
    src/screenshot/SmartRegionLoader.cpp
    src/core/Command.cpp
    "${REALMHEART_SCREENSHOT_PROTOCOL_CODE}"
)
add_dependencies(realmheart_screenshot realmheart_screenshot_protocol)
# The companion capture pipeline compiles the same screencopy sources
# into the shell when screenshot support is built (the default). With
# REALMHEART_ENABLE_SCREENSHOT=OFF the shell instead links the stub
# capture service, so the OFF configuration stays buildable without
# wlr-protocols/OpenCV (M-33).
if(TARGET realmheart_ui)
    target_sources(realmheart_ui PRIVATE
        src/services/companion/CaptureService.cpp
        src/screenshot/WaylandScreencopy.cpp
    )
    target_include_directories(realmheart_ui PRIVATE "${REALMHEART_SCREENSHOT_PROTOCOL_DIR}")
    target_sources(realmheart_ui PRIVATE "${REALMHEART_SCREENSHOT_PROTOCOL_CODE}")
    target_link_libraries(realmheart_ui PRIVATE PkgConfig::REALMHEART_SCREENSHOT_WAYLAND)
    add_dependencies(realmheart_ui realmheart_screenshot_protocol)
endif()
add_dependencies(realmheart_screenshot realmheart_screenshot_regions)
set_target_properties(realmheart_screenshot PROPERTIES
    OUTPUT_NAME "realmheart-screenshot"
)
target_include_directories(realmheart_screenshot PRIVATE
    src
    third_party
    "${REALMHEART_SCREENSHOT_PROTOCOL_DIR}"
)
target_compile_options(realmheart_screenshot PRIVATE ${REALMHEART_WARNING_FLAGS})
target_compile_definitions(realmheart_screenshot PRIVATE REALMHEART_VERSION="${PROJECT_VERSION}")
target_link_libraries(realmheart_screenshot PRIVATE
    realmheart_ui
    PkgConfig::GTK4
    PkgConfig::GTK4_LAYER_SHELL
    PkgConfig::REALMHEART_SCREENSHOT_WAYLAND
    Threads::Threads
)
else()
    message(STATUS "Realmheart screenshot tools disabled (REALMHEART_ENABLE_SCREENSHOT=OFF)")
    if(TARGET realmheart_ui)
        target_sources(realmheart_ui PRIVATE src/services/companion/CaptureServiceStub.cpp)
    endif()
endif()

add_executable(realmheart_power_menu_renderer
    src/powermenu-renderer/main.cpp
    src/core/Command.cpp
    src/core/ShellCommand.cpp
    src/core/ShellControl.cpp
    src/services/SessionManager.cpp
)
set_target_properties(realmheart_power_menu_renderer PROPERTIES
    OUTPUT_NAME "realmheart-power-menu-renderer"
)
target_include_directories(realmheart_power_menu_renderer PRIVATE src third_party)
target_compile_options(realmheart_power_menu_renderer PRIVATE ${REALMHEART_WARNING_FLAGS})
target_compile_definitions(realmheart_power_menu_renderer PRIVATE REALMHEART_VERSION="${PROJECT_VERSION}")
target_link_libraries(realmheart_power_menu_renderer PRIVATE
    realmheart_ui
    PkgConfig::GIO
    PkgConfig::GTK4
    PkgConfig::GTK4_LAYER_SHELL
    PkgConfig::GDK_PIXBUF
    PkgConfig::JPEG
    PkgConfig::EPOXY
    Threads::Threads
)

add_dependencies(realmheart realmheart_power_menu_renderer)

# Setuid-root PAM helper for the lockscreen. Installed with the
# setuid bit so the user shell can authenticate without root.
add_executable(realmheart_auth_helper
    src/auth-helper/main.cpp
)
set_target_properties(realmheart_auth_helper PROPERTIES
    OUTPUT_NAME "realmheart-auth-helper"
)
target_include_directories(realmheart_auth_helper PRIVATE src third_party)
target_compile_options(realmheart_auth_helper PRIVATE ${REALMHEART_WARNING_FLAGS})
target_link_libraries(realmheart_auth_helper PRIVATE pam)

# Standalone lockscreen surface harness. Not registered with CTest
# because layer-shell windows require the user's live Wayland session.
add_executable(realmheart_lockscreen_test
    src/lockscreen-test/main.cpp
)
set_target_properties(realmheart_lockscreen_test PROPERTIES
    OUTPUT_NAME "realmheart-lockscreen-test"
)
target_include_directories(realmheart_lockscreen_test PRIVATE src third_party)
target_compile_options(realmheart_lockscreen_test PRIVATE ${REALMHEART_WARNING_FLAGS})
target_link_libraries(realmheart_lockscreen_test PRIVATE
    realmheart_ui
    PkgConfig::GIO
    PkgConfig::GTK4
    PkgConfig::GTK4_LAYER_SHELL
    PkgConfig::GDK_PIXBUF
    PkgConfig::JPEG
    PkgConfig::EPOXY
    Threads::Threads
)

set(REALMHEART_NATIVE_WALLPAPER_BUILT OFF)
set(REALMHEART_HAVE_LIVE_WALLPAPER OFF)
if(REALMHEART_ENABLE_NATIVE_WALLPAPER)
    if(REALMHEART_ENABLE_LIVE_WALLPAPER)
        # Optional: live wallpaper support. Probing here (rather than wrapping
        # the whole renderer) is what lets a static-only build stay complete.
        pkg_check_modules(REALMHEART_AVFORMAT QUIET IMPORTED_TARGET libavformat)
        pkg_check_modules(REALMHEART_AVCODEC QUIET IMPORTED_TARGET libavcodec)
        pkg_check_modules(REALMHEART_AVUTIL QUIET IMPORTED_TARGET libavutil)
        pkg_check_modules(REALMHEART_SWSCALE QUIET IMPORTED_TARGET libswscale)
        if(REALMHEART_AVFORMAT_FOUND AND REALMHEART_AVCODEC_FOUND AND
           REALMHEART_AVUTIL_FOUND AND REALMHEART_SWSCALE_FOUND)
            set(REALMHEART_HAVE_LIVE_WALLPAPER ON)
        endif()
    endif()

    pkg_check_modules(WAYLAND_CLIENT QUIET IMPORTED_TARGET wayland-client)
    pkg_check_modules(WAYLAND_EGL QUIET IMPORTED_TARGET wayland-egl)
    pkg_check_modules(EGL QUIET IMPORTED_TARGET egl)
    pkg_check_modules(GLESV2 QUIET IMPORTED_TARGET glesv2)
    pkg_check_modules(WLR_PROTOCOLS QUIET wlr-protocols)
    pkg_check_modules(WAYLAND_PROTOCOLS QUIET wayland-protocols)
    find_program(WAYLAND_SCANNER_EXECUTABLE wayland-scanner)

    if(NOT REALMHEART_WLR_LAYER_SHELL_XML AND WLR_PROTOCOLS_FOUND)
        pkg_get_variable(WLR_PROTOCOLS_DATADIR wlr-protocols pkgdatadir)
        set(_realmheart_wlr_xml "${WLR_PROTOCOLS_DATADIR}/unstable/wlr-layer-shell-unstable-v1.xml")
        if(EXISTS "${_realmheart_wlr_xml}")
            set(REALMHEART_WLR_LAYER_SHELL_XML "${_realmheart_wlr_xml}")
        endif()
    endif()

    if(NOT REALMHEART_XDG_SHELL_XML AND WAYLAND_PROTOCOLS_FOUND)
        pkg_get_variable(WAYLAND_PROTOCOLS_DATADIR wayland-protocols pkgdatadir)
        set(_realmheart_xdg_xml "${WAYLAND_PROTOCOLS_DATADIR}/stable/xdg-shell/xdg-shell.xml")
        if(EXISTS "${_realmheart_xdg_xml}")
            set(REALMHEART_XDG_SHELL_XML "${_realmheart_xdg_xml}")
        endif()
    endif()

    if(WAYLAND_CLIENT_FOUND AND WAYLAND_EGL_FOUND AND EGL_FOUND AND
       GLESV2_FOUND AND GDK_PIXBUF_FOUND AND WAYLAND_SCANNER_EXECUTABLE AND
       REALMHEART_WLR_LAYER_SHELL_XML AND REALMHEART_XDG_SHELL_XML)
        set(REALMHEART_PROTOCOL_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated-protocols")
        file(MAKE_DIRECTORY "${REALMHEART_PROTOCOL_DIR}")

        # The protocol XML uses a C++ keyword as an argument name. Generate from a
        # build-local copy with that identifier renamed; wire compatibility is unchanged.
        set(REALMHEART_LAYER_SHELL_CPP_XML "${REALMHEART_PROTOCOL_DIR}/wlr-layer-shell-unstable-v1-cpp.xml")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${REALMHEART_WLR_LAYER_SHELL_XML}")
        file(READ "${REALMHEART_WLR_LAYER_SHELL_XML}" _realmheart_layer_shell_xml)
        string(REPLACE "<arg name=\"namespace\"" "<arg name=\"namespace_\"" _realmheart_layer_shell_xml "${_realmheart_layer_shell_xml}")
        file(WRITE "${REALMHEART_LAYER_SHELL_CPP_XML}" "${_realmheart_layer_shell_xml}")

        set(REALMHEART_LAYER_SHELL_HEADER "${REALMHEART_PROTOCOL_DIR}/wlr-layer-shell-unstable-v1-client-protocol.h")
        set(REALMHEART_LAYER_SHELL_CODE "${REALMHEART_PROTOCOL_DIR}/wlr-layer-shell-unstable-v1-protocol.c")
        add_custom_command(
            OUTPUT "${REALMHEART_LAYER_SHELL_HEADER}"
            COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" client-header "${REALMHEART_LAYER_SHELL_CPP_XML}" "${REALMHEART_LAYER_SHELL_HEADER}"
            DEPENDS "${REALMHEART_LAYER_SHELL_CPP_XML}"
            VERBATIM
        )
        add_custom_command(
            OUTPUT "${REALMHEART_LAYER_SHELL_CODE}"
            COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" private-code "${REALMHEART_LAYER_SHELL_CPP_XML}" "${REALMHEART_LAYER_SHELL_CODE}"
            DEPENDS "${REALMHEART_LAYER_SHELL_CPP_XML}"
            VERBATIM
        )

        set(REALMHEART_XDG_SHELL_CODE "${REALMHEART_PROTOCOL_DIR}/xdg-shell-protocol.c")
        add_custom_command(
            OUTPUT "${REALMHEART_XDG_SHELL_CODE}"
            COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" private-code "${REALMHEART_XDG_SHELL_XML}" "${REALMHEART_XDG_SHELL_CODE}"
            DEPENDS "${REALMHEART_XDG_SHELL_XML}"
            VERBATIM
        )

        add_executable(realmheart-wallpaper-renderer
            src/wallpaper-native/main.cpp
            src/wallpaper-native/NativeWallpaperRenderer.cpp
            src/wallpaper-native/source/RuntimeSourceRegistry.cpp
            src/wallpaper-native/source/StaticImageSource.cpp
            src/wallpaper-native/source/WallpaperMediaProbe.cpp
            src/wallpaper-native/video/VideoDecodeCoordinator.cpp
            # Counters are reported in every build, not only live-capable ones.
            src/wallpaper-native/video/WallpaperVideoStats.cpp
            # The crossfade pass exists in every build: a static wallpaper draws
            # through the same program and uniforms as a live one.
            src/wallpaper-native/gpu/WallpaperShaders.cpp
            src/wallpaper-native/gpu/YuvColorimetry.cpp
            "${REALMHEART_LAYER_SHELL_HEADER}"
            "${REALMHEART_LAYER_SHELL_CODE}"
            "${REALMHEART_XDG_SHELL_CODE}"
        )
        target_include_directories(realmheart-wallpaper-renderer PRIVATE src "${REALMHEART_PROTOCOL_DIR}")
        target_link_libraries(realmheart-wallpaper-renderer PRIVATE
            PkgConfig::WAYLAND_CLIENT
            PkgConfig::WAYLAND_EGL
            PkgConfig::EGL
            PkgConfig::GLESV2
            PkgConfig::GDK_PIXBUF
        )
        target_compile_options(realmheart-wallpaper-renderer PRIVATE ${REALMHEART_WARNING_FLAGS})
        target_compile_definitions(realmheart-wallpaper-renderer PRIVATE REALMHEART_VERSION="${PROJECT_VERSION}")

        # Live wallpaper support is additive: the static renderer above must
        # build and behave identically whether or not FFmpeg is available.
        if(REALMHEART_HAVE_LIVE_WALLPAPER)
            target_sources(realmheart-wallpaper-renderer PRIVATE
                src/wallpaper-native/source/VideoWallpaperSource.cpp
                src/wallpaper-native/gpu/CpuUploadFrameImporter.cpp
                src/wallpaper-native/video/VideoDecoder.cpp
                src/wallpaper-native/video/VideoFrameQueue.cpp
                src/wallpaper-native/video/FrameScheduler.cpp
            )
            target_link_libraries(realmheart-wallpaper-renderer PRIVATE
                PkgConfig::REALMHEART_AVFORMAT
                PkgConfig::REALMHEART_AVCODEC
                PkgConfig::REALMHEART_AVUTIL
                PkgConfig::REALMHEART_SWSCALE
            )
            target_compile_definitions(realmheart-wallpaper-renderer PRIVATE
                REALMHEART_HAVE_LIVE_WALLPAPER=1
            )
            message(STATUS "Live wallpaper support: enabled (libavformat ${REALMHEART_AVFORMAT_VERSION}, libavcodec ${REALMHEART_AVCODEC_VERSION}, libavutil ${REALMHEART_AVUTIL_VERSION}, libswscale ${REALMHEART_SWSCALE_VERSION})")
        else()
            message(STATUS "Live wallpaper support: disabled (FFmpeg development libraries unavailable or REALMHEART_ENABLE_LIVE_WALLPAPER=OFF); static wallpaper renderer still builds")
        endif()

        set(REALMHEART_NATIVE_WALLPAPER_BUILT ON)
    else()
        message(STATUS "Native wallpaper renderer disabled: one or more optional Wayland/EGL dependencies are unavailable")
    endif()
endif()

if(REALMHEART_ENABLE_SCREENSHOT)
    add_dependencies(realmheart realmheart_screenshot)
    find_program(REALMHEART_SCREENSHOT_WL_COPY NAMES wl-copy)
    find_program(REALMHEART_SCREENSHOT_TESSERACT NAMES tesseract)
    if(NOT REALMHEART_SCREENSHOT_WL_COPY)
        message(WARNING "Realmheart screenshot: wl-copy was not found; image/text clipboard export will fail at runtime")
    endif()
    if(NOT REALMHEART_SCREENSHOT_TESSERACT)
        message(STATUS "Realmheart screenshot: tesseract not found; screenshots work, OCR mode will be unavailable")
    endif()
endif()

# Build fingerprints: the dependency versions each pilot component resolved
# against at configure time.  Read back by the Doctor for build-versus-current
# comparisons; installed with the release resources.
include(cmake/RealmheartBuildFingerprint.cmake)
realmheart_add_build_fingerprint(realmheart-core
    DEPENDENCIES
        dep.lib.gtk4:${GTK4_VERSION}
        dep.lib.gtk4-layer-shell:${GTK4_LAYER_SHELL_VERSION}
        dep.lib.gio:${GIO_VERSION}
        dep.lib.epoxy:${EPOXY_VERSION}
        dep.lib.gdk-pixbuf:${GDK_PIXBUF_VERSION}
        dep.lib.jpeg:${JPEG_VERSION}
        dep.lib.sqlite3:${SQLITE3_VERSION}
)
realmheart_add_build_fingerprint(event-surface
    DEPENDENCIES
        dep.lib.sqlite3:${SQLITE3_VERSION}
        dep.lib.gio:${GIO_VERSION}
)
realmheart_add_build_fingerprint(lockscreen-auth
    DEPENDENCIES
        dep.lib.gtk4:${GTK4_VERSION}
        dep.lib.gio:${GIO_VERSION}
)
if(REALMHEART_ENABLE_SCREENSHOT)
    realmheart_add_build_fingerprint(screenshot
        DEPENDENCIES
            dep.lib.gtk4:${GTK4_VERSION}
            dep.lib.gtk4-layer-shell:${GTK4_LAYER_SHELL_VERSION}
            dep.wayland.client:${REALMHEART_SCREENSHOT_WAYLAND_VERSION}
            dep.opencv.ximgproc:${OpenCV_VERSION}
    )
endif()
if(REALMHEART_NATIVE_WALLPAPER_BUILT)
    realmheart_add_build_fingerprint(wallpaper-native
        DEPENDENCIES
            dep.wayland.client:${WAYLAND_CLIENT_VERSION}
            dep.wallpaper.wayland-egl:${WAYLAND_EGL_VERSION}
            dep.wallpaper.egl:${EGL_VERSION}
            dep.lib.glesv2:${GLESV2_VERSION}
            dep.lib.gdk-pixbuf:${GDK_PIXBUF_VERSION}
    )
    if(REALMHEART_HAVE_LIVE_WALLPAPER)
        # Live wallpaper capability is part of this build unit's identity, so
        # Doctor can tell a static-only build from a live-capable one.
        realmheart_add_build_fingerprint(wallpaper-native
            DEPENDENCIES
                dep.wallpaper.avformat:${REALMHEART_AVFORMAT_VERSION}
                dep.wallpaper.avcodec:${REALMHEART_AVCODEC_VERSION}
                dep.wallpaper.avutil:${REALMHEART_AVUTIL_VERSION}
                dep.wallpaper.swscale:${REALMHEART_SWSCALE_VERSION}
        )
    endif()
endif()
if(TARGET realmheart_fx)
    realmheart_add_build_fingerprint(realmheart-fx
        DEPENDENCIES
            dep.hyprland.devel:${HYPRLAND_VERSION}
            dep.lib.glesv2:${GLESV2_VERSION}
    )
endif()

if(TARGET realmheart_fx)
    install(TARGETS realmheart_fx LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/realmheart COMPONENT realmheart-fx)
    set(REALMHEART_PLUGIN_RELATIVE_DIR "../${CMAKE_INSTALL_LIBDIR}/realmheart")
    configure_file(
        "${CMAKE_SOURCE_DIR}/config/bin/realmheart-fx-load"
        "${CMAKE_CURRENT_BINARY_DIR}/realmheart-fx-load"
        @ONLY
    )
    install(
        PROGRAMS "${CMAKE_CURRENT_BINARY_DIR}/realmheart-fx-load"
        DESTINATION ${CMAKE_INSTALL_BINDIR}
        COMPONENT realmheart-fx
    )
endif()

install(TARGETS realmheart realmheart_power_menu_renderer RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT realmheart-core)
install(TARGETS realmheart_eventd realmheart_event_cli RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT event-surface)
if(REALMHEART_ENABLE_SCREENSHOT)
    install(TARGETS realmheart_screenshot RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT screenshot)
    install(TARGETS realmheart_screenshot_regions RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT screenshot)
endif()
install(TARGETS realmheart_auth_helper
    RUNTIME DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/realmheart
    PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE SETUID
    COMPONENT lockscreen-auth
)
# The helper must be root-owned as well as setuid. A normal unprivileged build
# must never produce a seemingly usable helper that AuthPam would execute.
find_program(REALMHEART_CHOWN_EXECUTABLE chown REQUIRED)
find_program(REALMHEART_CHMOD_EXECUTABLE chmod REQUIRED)
set(_realmheart_auth_helper_install_code [=[
    if(IS_ABSOLUTE "@REALMHEART_AUTH_HELPER_RELATIVE_PATH@")
        set(_realmheart_auth_helper
            "$ENV{DESTDIR}@REALMHEART_AUTH_HELPER_RELATIVE_PATH@"
        )
    else()
        # Keep CMAKE_INSTALL_PREFIX runtime-resolvable so
        # `cmake --install --prefix ...` updates the helper path as well as the
        # target files. DESTDIR is applied only by the generated install step.
        set(_realmheart_auth_helper
            "$ENV{DESTDIR}${CMAKE_INSTALL_PREFIX}/@REALMHEART_AUTH_HELPER_RELATIVE_PATH@"
        )
    endif()
    if("$ENV{DESTDIR}" STREQUAL "" OR
       NOT "$ENV{REALMHEART_ALLOW_UNPRIVILEGED_STAGED_INSTALL}" STREQUAL "1")
        execute_process(
            COMMAND "@REALMHEART_CHOWN_EXECUTABLE@" root:root "${_realmheart_auth_helper}"
            RESULT_VARIABLE _realmheart_auth_helper_chown_result
        )
        if(_realmheart_auth_helper_chown_result)
            message(FATAL_ERROR
                "Realmheart: unable to make auth helper root-owned at ${_realmheart_auth_helper}; "
                "run the install step with root privileges"
            )
        endif()
    else()
        message(WARNING
            "Realmheart: leaving staged auth helper ownership unchanged for an "
            "explicit unprivileged packaging install"
        )
    endif()
    execute_process(
        COMMAND "@REALMHEART_CHMOD_EXECUTABLE@" 4755 "${_realmheart_auth_helper}"
        RESULT_VARIABLE _realmheart_auth_helper_mode_result
    )
    if(_realmheart_auth_helper_mode_result)
        message(FATAL_ERROR
            "Realmheart: unable to set secure mode 4755 on auth helper at ${_realmheart_auth_helper}"
        )
    endif()
]=])
string(REPLACE
    "@REALMHEART_AUTH_HELPER_RELATIVE_PATH@"
    "${CMAKE_INSTALL_LIBEXECDIR}/realmheart/realmheart-auth-helper"
    _realmheart_auth_helper_install_code
    "${_realmheart_auth_helper_install_code}"
)
string(REPLACE
    "@REALMHEART_CHOWN_EXECUTABLE@"
    "${REALMHEART_CHOWN_EXECUTABLE}"
    _realmheart_auth_helper_install_code
    "${_realmheart_auth_helper_install_code}"
)
string(REPLACE
    "@REALMHEART_CHMOD_EXECUTABLE@"
    "${REALMHEART_CHMOD_EXECUTABLE}"
    _realmheart_auth_helper_install_code
    "${_realmheart_auth_helper_install_code}"
)
install(CODE "${_realmheart_auth_helper_install_code}" COMPONENT lockscreen-auth)
unset(_realmheart_auth_helper_install_code)
if(REALMHEART_NATIVE_WALLPAPER_BUILT)
    install(TARGETS realmheart-wallpaper-renderer RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} COMPONENT wallpaper-native)
endif()
install(DIRECTORY assets/ DESTINATION ${CMAKE_INSTALL_DATADIR}/realmheart/assets COMPONENT realmheart-core)
install(DIRECTORY styles/ DESTINATION ${CMAKE_INSTALL_DATADIR}/realmheart/styles COMPONENT realmheart-core)
install(DIRECTORY effects/ DESTINATION ${CMAKE_INSTALL_DATADIR}/realmheart/effects COMPONENT realmheart-core)
get_property(REALMHEART_BUILD_FINGERPRINT_FILES GLOBAL PROPERTY REALMHEART_BUILD_FINGERPRINT_FILES)
if(REALMHEART_BUILD_FINGERPRINT_FILES)
    install(DIRECTORY "${CMAKE_BINARY_DIR}/build-fingerprints/"
            DESTINATION ${CMAKE_INSTALL_DATADIR}/realmheart/build-fingerprints
            COMPONENT realmheart-core
            FILES_MATCHING PATTERN "*.json")
endif()
# PAM service for the lockscreen (requires root at install time).
install(FILES config/pam/realmheart-lockscreen DESTINATION ${CMAKE_INSTALL_SYSCONFDIR}/pam.d COMPONENT lockscreen-auth)

# Optional post-transaction integration: the pacman hook only records that
# packages changed; the Doctor correlates the change afterwards. Installed
# system-side by the installer and removed again on uninstall.
install(
    PROGRAMS config/pacman/realmheart-post-update-marker.sh
    DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/realmheart
    RENAME realmheart-post-update-marker
    COMPONENT realmheart-core
)
configure_file(
    "${CMAKE_SOURCE_DIR}/cmake/RealmheartInstallPostUpdateHook.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/cmake/RealmheartInstallPostUpdateHook.cmake"
    @ONLY
)
install(
    SCRIPT "${CMAKE_CURRENT_BINARY_DIR}/cmake/RealmheartInstallPostUpdateHook.cmake"
    COMPONENT realmheart-core
)

# Realmheart Doctor Acceptance MVP and shared maintenance contract. These are
# pure-Python/read-only at runtime and deliberately ship with Realmheart so the
# installer can obtain an independent post-install acceptance verdict without
# fetching anything from the network.
install(
    PROGRAMS tools/realmheart-doctor.py
    DESTINATION ${CMAKE_INSTALL_BINDIR}
    RENAME realmheart-doctor
    COMPONENT realmheart-core
)
install(
    DIRECTORY realmheart_doctor realmheart_maintenance
    DESTINATION ${CMAKE_INSTALL_DATADIR}/realmheart/python
    COMPONENT realmheart-core
    FILES_MATCHING PATTERN "*.py"
)
install(
    DIRECTORY components/
    DESTINATION ${CMAKE_INSTALL_DATADIR}/realmheart/components
    COMPONENT realmheart-core
    FILES_MATCHING PATTERN "*.toml"
)

include(CTest)
if(BUILD_TESTING)
    find_package(GTest REQUIRED)
    find_program(DBUS_RUN_SESSION_EXECUTABLE dbus-run-session REQUIRED)

    if(GTest_VERSION)
        realmheart_add_build_fingerprint(native-tests
            DEPENDENCIES
                dep.verification.gtest:${GTest_VERSION}
        )
    elseif(GTEST_VERSION_STRING)
        realmheart_add_build_fingerprint(native-tests
            DEPENDENCIES
                dep.verification.gtest:${GTEST_VERSION_STRING}
        )
    endif()

    function(realmheart_configure_test target)
        target_include_directories(${target} PRIVATE src third_party)
        # Many of the lightweight tests use assert(). RelWithDebInfo/Release
        # define NDEBUG globally, which would compile those assertions away and
        # leave their sampled values unused under -Werror. Keep assertions live
        # for test targets regardless of the runtime build type.
        target_compile_options(${target} PRIVATE ${REALMHEART_WARNING_FLAGS} -UNDEBUG)
        target_link_libraries(${target} PRIVATE Threads::Threads)
    endfunction()

    function(realmheart_register_test target)
        realmheart_configure_test(${target})
        add_test(NAME ${target} COMMAND ${target})
        set_tests_properties(${target} PROPERTIES TIMEOUT 20)
    endfunction()

    function(realmheart_register_dbus_test target)
        realmheart_configure_test(${target})
        if(DBUS_RUN_SESSION_EXECUTABLE)
            add_test(NAME ${target} COMMAND ${DBUS_RUN_SESSION_EXECUTABLE} -- $<TARGET_FILE:${target}>)
        else()
            message(FATAL_ERROR
                "Realmheart: ${target} requires dbus-run-session for an isolated session bus"
            )
        endif()
        set_tests_properties(${target} PROPERTIES TIMEOUT 20)
    endfunction()

    add_executable(
        realmheart_event_protocol_tests
        tests/EventProtocolTests.cpp
    )
    target_link_libraries(realmheart_event_protocol_tests PRIVATE realmheart_event_core)
    realmheart_register_test(realmheart_event_protocol_tests)

    add_executable(
        realmheart_event_store_tests
        tests/EventStoreTests.cpp
    )
    target_link_libraries(realmheart_event_store_tests PRIVATE realmheart_event_core)
    realmheart_register_test(realmheart_event_store_tests)

    add_executable(
        realmheart_event_persistence_tests
        tests/EventPersistenceTests.cpp
    )
    target_link_libraries(realmheart_event_persistence_tests PRIVATE realmheart_event_core)
    realmheart_register_test(realmheart_event_persistence_tests)

    add_executable(
        realmheart_event_rate_limiter_tests
        tests/EventRateLimiterTests.cpp
        src/eventd/RateLimiter.cpp
    )
    target_link_libraries(realmheart_event_rate_limiter_tests PRIVATE Threads::Threads)
    target_include_directories(realmheart_event_rate_limiter_tests PRIVATE src third_party)
    target_compile_options(realmheart_event_rate_limiter_tests PRIVATE ${REALMHEART_WARNING_FLAGS})
    realmheart_register_test(realmheart_event_rate_limiter_tests)

    add_executable(
        realmheart_event_fallback_notifier_tests
        tests/EventFallbackNotifierTests.cpp
        src/eventd/FallbackNotifier.cpp
    )
    target_link_libraries(realmheart_event_fallback_notifier_tests PRIVATE realmheart_event_core)
    realmheart_register_test(realmheart_event_fallback_notifier_tests)

    add_executable(
        realmheart_event_surface_geometry_tests
        tests/EventSurfaceGeometryTests.cpp
        src/core/DisplayTier.cpp
        src/core/MonitorContext.cpp
        src/ui/events/EventSurfaceGeometry.cpp
    )
    target_include_directories(realmheart_event_surface_geometry_tests PRIVATE src third_party)
    target_compile_options(realmheart_event_surface_geometry_tests PRIVATE ${REALMHEART_WARNING_FLAGS})
    realmheart_register_test(realmheart_event_surface_geometry_tests)

    add_executable(
        realmheart_event_daemon_integration_tests
        tests/EventDaemonIntegrationTests.cpp
        src/eventd/EventDaemonServer.cpp
        src/eventd/RateLimiter.cpp
        src/eventd/FallbackNotifier.cpp
    )
    target_link_libraries(realmheart_event_daemon_integration_tests PRIVATE realmheart_event_core)
    realmheart_register_test(realmheart_event_daemon_integration_tests)

    add_executable(
        realmheart_display_tier_tests
        tests/DisplayTierTests.cpp
        src/core/DisplayTier.cpp
    )
    realmheart_register_test(realmheart_display_tier_tests)

    add_executable(realmheart_command_tests tests/CommandTests.cpp src/core/Command.cpp)
    realmheart_register_test(realmheart_command_tests)

    add_executable(
        realmheart_doctor_boot_tests
        tests/DoctorBootTests.cpp
        src/core/DoctorBoot.cpp
        src/core/Command.cpp
    )
    realmheart_register_test(realmheart_doctor_boot_tests)

    add_executable(
        realmheart_doctor_action_tests
        tests/DoctorActionTests.cpp
        src/core/DoctorActions.cpp
        src/core/DoctorBoot.cpp
        src/core/Command.cpp
    )
    target_include_directories(realmheart_doctor_action_tests PRIVATE src third_party)
    realmheart_register_test(realmheart_doctor_action_tests)

    if(REALMHEART_ENABLE_SCREENSHOT)
        add_executable(
            realmheart_screenshot_contract_tests
            tests/ScreenshotContractTests.cpp
            src/screenshot/OcrEngine.cpp
        )
        target_link_libraries(
            realmheart_screenshot_contract_tests
            PRIVATE
            PkgConfig::GIO
            PkgConfig::GDK_PIXBUF
        )
        target_compile_definitions(
            realmheart_screenshot_contract_tests
            PRIVATE REALMHEART_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
        )
        realmheart_register_test(realmheart_screenshot_contract_tests)

        add_test(
            NAME realmheart_screenshot_utility_contracts
            COMMAND bash ${CMAKE_SOURCE_DIR}/tests/ScreenshotUtilityTests.sh ${CMAKE_SOURCE_DIR}
        )
        set_tests_properties(realmheart_screenshot_utility_contracts PROPERTIES TIMEOUT 30)
    endif()

    add_executable(
        realmheart_auth_protocol_tests
        tests/AuthPamTests.cpp
        src/ui/lockscreen/AuthPam.cpp
    )
    target_link_libraries(realmheart_auth_protocol_tests PRIVATE PkgConfig::GIO)
    realmheart_register_test(realmheart_auth_protocol_tests)

    add_test(
        NAME realmheart_lock_routing_contracts
        COMMAND bash ${CMAKE_SOURCE_DIR}/tests/LockRoutingTests.sh ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(realmheart_lock_routing_contracts PROPERTIES TIMEOUT 20)

    add_executable(realmheart_task_executor_tests
        tests/TaskExecutorTests.cpp
        src/core/TaskExecutor.cpp
    )
    realmheart_register_test(realmheart_task_executor_tests)

    add_executable(
        realmheart_restart_handshake_tests
        tests/RestartHandshakeTests.cpp
    )
    realmheart_register_test(realmheart_restart_handshake_tests)

    add_executable(
        realmheart_transition_timeline_tests
        tests/TransitionTimelineTests.cpp
        src/effects/core/TransitionTimeline.cpp
    )
    realmheart_register_test(realmheart_transition_timeline_tests)

    add_executable(
        realmheart_effect_frame_tests
        tests/EffectFrameTests.cpp
        src/effects/core/EffectFrame.cpp
    )
    realmheart_register_test(realmheart_effect_frame_tests)

    add_executable(
        realmheart_shell_effect_view_tests
        tests/ShellEffectViewTests.cpp
        src/effects/shell/ShellEffectView.cpp
    )
    target_link_libraries(realmheart_shell_effect_view_tests PRIVATE PkgConfig::GTK4)
    realmheart_register_test(realmheart_shell_effect_view_tests)
    set_tests_properties(realmheart_shell_effect_view_tests PROPERTIES
        SKIP_RETURN_CODE 77
        LABELS "isolated-gtk"
    )

    add_executable(
        realmheart_shell_shader_renderer_tests
        tests/ShellShaderRendererTests.cpp
        src/effects/shell/ShellShaderRenderer.cpp
        src/effects/core/EffectRegistry.cpp
        src/effects/core/ShaderPlayback.cpp
        src/effects/core/ShaderSource.cpp
        src/core/TaskExecutor.cpp
    )
    target_compile_definitions(realmheart_shell_shader_renderer_tests PRIVATE
        REALMHEART_INSTALL_EFFECT_DIR="${CMAKE_INSTALL_FULL_DATADIR}/realmheart/effects"
        REALMHEART_SOURCE_EFFECT_DIR="${CMAKE_SOURCE_DIR}/effects"
    )
    target_link_libraries(
        realmheart_shell_shader_renderer_tests
        PRIVATE
        PkgConfig::GTK4
        PkgConfig::EPOXY
        GTest::gtest
        GTest::gtest_main
    )
    realmheart_register_test(realmheart_shell_shader_renderer_tests)

    add_executable(
        realmheart_effect_registry_tests
        tests/EffectRegistryTests.cpp
        src/effects/core/EffectRegistry.cpp
    )
    realmheart_register_test(realmheart_effect_registry_tests)

    add_executable(
        realmheart_window_effect_registry_tests
        tests/WindowEffectRegistryTests.cpp
        plugins/realmheart-fx/WindowEffectRegistry.cpp
    )
    target_include_directories(
        realmheart_window_effect_registry_tests
        PRIVATE plugins/realmheart-fx
    )
    target_compile_definitions(
        realmheart_window_effect_registry_tests
        PRIVATE REALMHEART_TEST_WINDOW_EFFECT_DIR="${CMAKE_SOURCE_DIR}/effects/windows"
    )
    realmheart_register_test(realmheart_window_effect_registry_tests)

    add_executable(
        realmheart_window_effect_config_tests
        tests/WindowEffectConfigTests.cpp
        plugins/realmheart-fx/WindowEffectConfig.cpp
        plugins/realmheart-fx/WindowEffectRegistry.cpp
    )
    target_include_directories(
        realmheart_window_effect_config_tests
        PRIVATE plugins/realmheart-fx
    )
    target_compile_definitions(
        realmheart_window_effect_config_tests
        PRIVATE REALMHEART_TEST_WINDOW_EFFECT_DIR="${CMAKE_SOURCE_DIR}/effects/windows"
    )
    realmheart_register_test(realmheart_window_effect_config_tests)

    add_executable(
        realmheart_window_effect_policy_tests
        tests/WindowEffectPolicyTests.cpp
        plugins/realmheart-fx/WindowEffectConfig.cpp
        plugins/realmheart-fx/WindowEffectPolicy.cpp
        plugins/realmheart-fx/WindowEffectRegistry.cpp
    )
    target_include_directories(
        realmheart_window_effect_policy_tests
        PRIVATE plugins/realmheart-fx
    )
    target_compile_definitions(
        realmheart_window_effect_policy_tests
        PRIVATE REALMHEART_TEST_WINDOW_EFFECT_DIR="${CMAKE_SOURCE_DIR}/effects/windows"
    )
    realmheart_register_test(realmheart_window_effect_policy_tests)

    add_test(
        NAME realmheart_fx_loader_contracts
        COMMAND bash ${CMAKE_SOURCE_DIR}/tests/RealmheartFxLoaderTests.sh ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(realmheart_fx_loader_contracts PROPERTIES TIMEOUT 20)


    add_executable(
        realmheart_shader_playback_tests
        tests/ShaderPlaybackTests.cpp
        src/effects/core/ShaderPlayback.cpp
    )
    realmheart_register_test(realmheart_shader_playback_tests)

    add_executable(
        realmheart_shader_source_tests
        tests/ShaderSourceTests.cpp
        src/effects/core/ShaderSource.cpp
        src/core/TaskExecutor.cpp
    )
    target_compile_definitions(realmheart_shader_source_tests PRIVATE
        REALMHEART_INSTALL_EFFECT_DIR="${CMAKE_INSTALL_FULL_DATADIR}/realmheart/effects"
        REALMHEART_SOURCE_EFFECT_DIR="${CMAKE_SOURCE_DIR}/effects"
    )
    target_link_libraries(
        realmheart_shader_source_tests
        PRIVATE PkgConfig::GTK4 GTest::gtest GTest::gtest_main
    )
    realmheart_register_test(realmheart_shader_source_tests)

    add_executable(realmheart_shell_command_tests tests/ShellCommandTests.cpp src/core/ShellCommand.cpp)
    realmheart_register_test(realmheart_shell_command_tests)

    add_executable(
        realmheart_shell_control_delivery_tests
        tests/ShellControlDeliveryTests.cpp
        src/core/ShellCommand.cpp
        src/core/ShellControl.cpp
    )
    target_link_libraries(realmheart_shell_control_delivery_tests PRIVATE PkgConfig::GIO)
    realmheart_register_dbus_test(realmheart_shell_control_delivery_tests)

    # The compositor-backed stress probe is never part of the default suite.
    # Registration requires an operator-provided display/socket reserved for an
    # isolated compositor; this prevents CTest from mutating the live desktop.
    add_executable(
        realmheart_lifetime_stress
        tests/ShellLifetimeStress.cpp
        ${REALMHEART_RUNTIME_SOURCES}
    )
    target_include_directories(realmheart_lifetime_stress PRIVATE src third_party)
    target_compile_options(realmheart_lifetime_stress PRIVATE ${REALMHEART_WARNING_FLAGS})
    target_link_libraries(realmheart_lifetime_stress PRIVATE
        realmheart_ui
        PkgConfig::GIO
        Threads::Threads
    )
    if(REALMHEART_REGISTER_LIVE_COMPOSITOR_TESTS)
        if(REALMHEART_ISOLATED_WAYLAND_DISPLAY STREQUAL "")
            message(FATAL_ERROR
                "REALMHEART_REGISTER_LIVE_COMPOSITOR_TESTS requires "
                "REALMHEART_ISOLATED_WAYLAND_DISPLAY to name an isolated compositor socket"
            )
        endif()
        add_test(
            NAME realmheart_lifetime_stress
            COMMAND ${CMAKE_COMMAND} -E env
                WAYLAND_DISPLAY=${REALMHEART_ISOLATED_WAYLAND_DISPLAY}
                $<TARGET_FILE:realmheart_lifetime_stress>
                --iterations 20
        )
        set_tests_properties(realmheart_lifetime_stress PROPERTIES
            TIMEOUT 60
            LABELS "isolated-compositor"
        )
    endif()

    add_executable(
        realmheart_character_animator_tests
        tests/CharacterAnimatorTests.cpp
        src/animation/character/CharacterAnimator.cpp
    )
    realmheart_register_test(realmheart_character_animator_tests)

    add_executable(
        realmheart_character_expression_animator_tests
        tests/CharacterExpressionAnimatorTests.cpp
        src/animation/character/CharacterExpressionAnimator.cpp
    )
    realmheart_register_test(realmheart_character_expression_animator_tests)

    add_executable(
        realmheart_hair_mesh_tests
        tests/HairMeshTests.cpp
        src/animation/character/HairMesh.cpp
    )
    realmheart_register_test(realmheart_hair_mesh_tests)

    add_executable(
        realmheart_character_hair_mode_tests
        tests/CharacterHairModeTests.cpp
        src/animation/character/CharacterHairMode.cpp
    )
    realmheart_register_test(realmheart_character_hair_mode_tests)

    add_executable(
        realmheart_character_quality_preset_tests
        tests/CharacterQualityPresetTests.cpp
        src/animation/character/CharacterQualityPreset.cpp
        src/animation/character/CharacterHairMode.cpp
    )
    realmheart_register_test(realmheart_character_quality_preset_tests)

    add_executable(
        realmheart_hair_flow_warp_tests
        tests/HairFlowWarpTests.cpp
        src/animation/character/HairFlowWarp.cpp
        src/animation/layered/FlowWarp.cpp
    )
    realmheart_register_test(realmheart_hair_flow_warp_tests)

    add_executable(
        realmheart_layered_flow_warp_tests
        tests/LayeredFlowWarpTests.cpp
        src/animation/layered/FlowWarp.cpp
    )
    realmheart_register_test(realmheart_layered_flow_warp_tests)

    add_executable(
        realmheart_directional_strip_mesh_tests
        tests/DirectionalStripMeshTests.cpp
        src/animation/layered/DirectionalStripMesh.cpp
    )
    realmheart_register_test(realmheart_directional_strip_mesh_tests)

    add_executable(
        realmheart_spring_motion_tests
        tests/SpringMotionTests.cpp
        src/animation/layered/SpringMotion.cpp
    )
    realmheart_register_test(realmheart_spring_motion_tests)

    add_executable(
        realmheart_character_manifest_tests
        tests/CharacterManifestTests.cpp
        src/core/DisplayTier.cpp
        src/ui/sidebar/SidebarGeometry.cpp
        src/animation/character/CharacterManifest.cpp
    )
    target_compile_definitions(realmheart_character_manifest_tests PRIVATE
        REALMHEART_TEST_TESSIA_ROOT="${CMAKE_SOURCE_DIR}/assets/characters/tessia"
    )
    realmheart_register_test(realmheart_character_manifest_tests)

    add_executable(
        realmheart_character_compositor_tests
        tests/CharacterCompositorTests.cpp
        src/core/DisplayTier.cpp
        src/animation/character/CharacterAnimator.cpp
        src/animation/character/CharacterExpressionAnimator.cpp
        src/animation/character/CharacterHairMode.cpp
        src/animation/character/CharacterManifest.cpp
        src/animation/character/HairFlowWarp.cpp
        src/animation/character/HairMesh.cpp
        src/animation/character/CharacterCompositor.cpp
        src/animation/layered/FlowWarp.cpp
    )
    target_compile_definitions(realmheart_character_compositor_tests PRIVATE
        REALMHEART_TEST_TESSIA_ROOT="${CMAKE_SOURCE_DIR}/assets/characters/tessia"
    )
    target_link_libraries(realmheart_character_compositor_tests PRIVATE PkgConfig::GTK4)
    realmheart_register_test(realmheart_character_compositor_tests)

    add_executable(
        realmheart_workspace_overview_assets_tests
        tests/WorkspaceOverviewAssetsTests.cpp
        src/core/DisplayTier.cpp
        src/ui/workspace/WorkspaceOverviewAssets.cpp
    )
    realmheart_register_test(realmheart_workspace_overview_assets_tests)

    add_executable(
        realmheart_monitor_context_tests
        tests/MonitorContextTests.cpp
        src/core/DisplayTier.cpp
        src/core/MonitorContext.cpp
    )
    realmheart_register_test(realmheart_monitor_context_tests)

    add_executable(
        realmheart_workspace_overview_viewport_tests
        tests/WorkspaceOverviewViewportTests.cpp
    )
    target_include_directories(realmheart_workspace_overview_viewport_tests PRIVATE src)
    realmheart_register_test(realmheart_workspace_overview_viewport_tests)

    add_executable(
        realmheart_sidebar_geometry_tests
        tests/SidebarGeometryTests.cpp
        src/core/DisplayTier.cpp
        src/ui/sidebar/SidebarGeometry.cpp
    )
    realmheart_register_test(realmheart_sidebar_geometry_tests)

    add_executable(
        realmheart_bar_geometry_tests
        tests/BarGeometryTests.cpp
        src/core/DisplayTier.cpp
    )
    realmheart_register_test(realmheart_bar_geometry_tests)

    add_executable(
        realmheart_notes_geometry_tests
        tests/NotesGeometryTests.cpp
        src/core/DisplayTier.cpp
        src/ui/NotesGeometry.cpp
    )
    realmheart_register_test(realmheart_notes_geometry_tests)

    add_executable(
        realmheart_launcher_geometry_tests
        tests/LauncherGeometryTests.cpp
        src/core/DisplayTier.cpp
        src/ui/launcher/LauncherGeometry.cpp
    )
    realmheart_register_test(realmheart_launcher_geometry_tests)

    add_executable(
        realmheart_launcher_open_policy_tests
        tests/LauncherOpenPolicyTests.cpp
    )
    realmheart_register_test(realmheart_launcher_open_policy_tests)

    add_executable(
        realmheart_resolution_asset_package_tests
        tests/ResolutionAssetPackageTests.cpp
        src/core/DisplayTier.cpp
        src/ui/workspace/WorkspaceOverviewAssets.cpp
    )
    target_compile_definitions(realmheart_resolution_asset_package_tests PRIVATE
        REALMHEART_TEST_ASSET_ROOT="${CMAKE_SOURCE_DIR}/assets"
    )
    realmheart_register_test(realmheart_resolution_asset_package_tests)

    add_executable(
        realmheart_resolution_diagnostics_tests
        tests/ResolutionDiagnosticsTests.cpp
        src/core/DisplayTier.cpp
        src/core/MonitorContext.cpp
        src/ui/AssetResolver.cpp
        src/ui/ResolutionDiagnostics.cpp
        src/ui/NotesGeometry.cpp
        src/ui/launcher/LauncherGeometry.cpp
        src/ui/sidebar/SidebarGeometry.cpp
        src/ui/workspace/WorkspaceOverviewAssets.cpp
    )
    target_compile_definitions(realmheart_resolution_diagnostics_tests PRIVATE
        REALMHEART_INSTALL_ASSET_DIR="${CMAKE_INSTALL_FULL_DATADIR}/realmheart/assets"
        REALMHEART_SOURCE_ASSET_DIR="${CMAKE_SOURCE_DIR}/assets"
    )
    realmheart_register_test(realmheart_resolution_diagnostics_tests)

    # This executable is a probe invoked by the staged-install CTest script;
    # it is not a standalone test entry.
    add_executable(
        realmheart_installed_asset_root_probe
        tests/InstalledAssetRootTests.cpp
        src/core/DisplayTier.cpp
        src/ui/AssetResolver.cpp
        src/ui/workspace/WorkspaceOverviewAssets.cpp
        src/animation/character/CharacterManifest.cpp
    )
    target_compile_definitions(realmheart_installed_asset_root_probe PRIVATE
        REALMHEART_INSTALL_ASSET_DIR="${CMAKE_BINARY_DIR}/realmheart-installed-root-test/opt/realmheart-test/${CMAKE_INSTALL_DATADIR}/realmheart/assets"
        REALMHEART_SOURCE_ASSET_DIR="${CMAKE_BINARY_DIR}/realmheart-installed-root-test/no-source-assets"
    )
    realmheart_configure_test(realmheart_installed_asset_root_probe)

    add_test(
        NAME realmheart_installed_asset_root_tests
        COMMAND "${CMAKE_COMMAND}"
            -DREALMHEART_BUILD_DIR=${CMAKE_BINARY_DIR}
            -DREALMHEART_STAGE_DIR=${CMAKE_BINARY_DIR}/realmheart-installed-root-test
            -DREALMHEART_TEST_EXECUTABLE=$<TARGET_FILE:realmheart_installed_asset_root_probe>
            -DREALMHEART_INSTALL_PREFIX=/opt/realmheart-test
            -DREALMHEART_INSTALL_DATADIR=${CMAKE_INSTALL_DATADIR}
            -P ${CMAKE_SOURCE_DIR}/tests/InstalledAssetRootTest.cmake
    )
    set_tests_properties(realmheart_installed_asset_root_tests PROPERTIES TIMEOUT 60)

    add_executable(realmheart_audio_tests tests/AudioTests.cpp src/core/Command.cpp src/services/Audio.cpp)
    realmheart_register_test(realmheart_audio_tests)

    add_executable(realmheart_audio_streams_tests tests/AudioStreamsTests.cpp src/core/Command.cpp src/services/AudioStreams.cpp)
    realmheart_register_test(realmheart_audio_streams_tests)

    add_executable(
        realmheart_audio_monitor_tests
        tests/AudioMonitorTests.cpp
        src/core/Command.cpp
        src/core/TaskExecutor.cpp
        src/services/Audio.cpp
        src/services/AudioMonitor.cpp
    )
    target_link_libraries(realmheart_audio_monitor_tests PRIVATE PkgConfig::GIO)
    realmheart_register_test(realmheart_audio_monitor_tests)

    add_executable(realmheart_bar_services_tests tests/BarServicesTests.cpp src/services/BatteryService.cpp src/services/MediaService.cpp)
    target_link_libraries(realmheart_bar_services_tests PRIVATE PkgConfig::GIO)
    realmheart_register_dbus_test(realmheart_bar_services_tests)

    add_executable(
        realmheart_taskbar_contract_tests
        tests/TaskbarContractsTests.cpp
        src/core/TaskExecutor.cpp
    )
    target_link_libraries(realmheart_taskbar_contract_tests PRIVATE PkgConfig::GTK4)
    realmheart_register_test(realmheart_taskbar_contract_tests)

    add_executable(realmheart_battery_service_tests tests/BatteryServiceTests.cpp src/services/BatteryService.cpp)
    realmheart_register_test(realmheart_battery_service_tests)

    add_executable(realmheart_bluetooth_tests tests/BluetoothTests.cpp src/core/Command.cpp src/services/Bluetooth.cpp)
    realmheart_register_test(realmheart_bluetooth_tests)

    add_executable(realmheart_brightness_tests tests/BrightnessTests.cpp src/core/Command.cpp src/services/Brightness.cpp)
    realmheart_register_test(realmheart_brightness_tests)

    add_executable(realmheart_gamemode_tests tests/GameModeTests.cpp src/core/Command.cpp src/services/GameMode.cpp)
    realmheart_register_test(realmheart_gamemode_tests)

    add_executable(realmheart_workspace_tests tests/HyprlandWorkspacesTests.cpp src/core/Command.cpp src/services/HyprlandWorkspaces.cpp)
    realmheart_register_test(realmheart_workspace_tests)

    add_executable(
        realmheart_workspace_overview_model_tests
        tests/WorkspaceOverviewModelTests.cpp
        src/ui/workspace/WorkspaceOverviewModel.cpp
    )
    realmheart_register_test(realmheart_workspace_overview_model_tests)

    add_executable(
        realmheart_workspace_overview_runtime_policy_tests
        tests/WorkspaceOverviewRuntimePolicyTests.cpp
        src/effects/core/TransitionTimeline.cpp
    )
    realmheart_register_test(realmheart_workspace_overview_runtime_policy_tests)

    add_executable(
        realmheart_workspace_morph_model_tests
        tests/WorkspaceMorphModelTests.cpp
        src/ui/workspace/animation/WorkspaceMorphModel.cpp
    )
    realmheart_register_test(realmheart_workspace_morph_model_tests)

    add_executable(
        realmheart_workspace_morph_frontier_tests
        tests/WorkspaceMorphFrontierTests.cpp
        src/ui/workspace/animation/WorkspaceMorphFrontier.cpp
    )
    realmheart_register_test(realmheart_workspace_morph_frontier_tests)

    add_executable(
        realmheart_workspace_morph_viewport_tests
        tests/WorkspaceMorphViewportTests.cpp
        src/ui/bar/VerticalBarModel.cpp
    )
    realmheart_register_test(realmheart_workspace_morph_viewport_tests)

    add_executable(
        realmheart_workspace_morph_shader_data_tests
        tests/WorkspaceMorphShaderDataTests.cpp
        src/ui/workspace/animation/WorkspaceMorphModel.cpp
        src/ui/workspace/animation/WorkspaceMorphShaderData.cpp
    )
    realmheart_register_test(realmheart_workspace_morph_shader_data_tests)

    add_executable(
        realmheart_workspace_morph_renderer_state_tests
        tests/WorkspaceMorphRendererStateTests.cpp
        src/ui/workspace/animation/WorkspaceMorphRendererState.cpp
    )
    realmheart_register_test(realmheart_workspace_morph_renderer_state_tests)

    add_executable(
        realmheart_workspace_morph_presentation_tests
        tests/WorkspaceMorphPresentationTests.cpp
        src/ui/workspace/animation/WorkspaceMorphPresentation.cpp
    )
    realmheart_register_test(realmheart_workspace_morph_presentation_tests)

    add_executable(
        realmheart_workspace_morph_diagnostics_tests
        tests/WorkspaceMorphDiagnosticsTests.cpp
        src/ui/workspace/animation/WorkspaceMorphDiagnostics.cpp
    )
    realmheart_register_test(realmheart_workspace_morph_diagnostics_tests)

    add_executable(realmheart_hyprland_event_monitor_tests tests/HyprlandEventMonitorTests.cpp src/services/HyprlandEventMonitor.cpp)
    realmheart_register_test(realmheart_hyprland_event_monitor_tests)

    add_executable(
        realmheart_connectivity_monitor_tests
        tests/ConnectivityMonitorTests.cpp
        src/services/ConnectivityMonitor.cpp
    )
    target_link_libraries(realmheart_connectivity_monitor_tests PRIVATE PkgConfig::GIO)
    realmheart_register_dbus_test(realmheart_connectivity_monitor_tests)

    add_executable(
        realmheart_connectivity_settings_tests
        tests/ConnectivitySettingsAppsTests.cpp
    )
    target_link_libraries(
        realmheart_connectivity_settings_tests
        PRIVATE GTest::gtest GTest::gtest_main
    )
    realmheart_register_test(realmheart_connectivity_settings_tests)

    add_executable(
        realmheart_hyprland_application_monitor_tests
        tests/HyprlandApplicationMonitorTests.cpp
        src/services/HyprlandApplicationMonitor.cpp
        src/services/HyprlandEventMonitor.cpp
    )
    target_link_libraries(
        realmheart_hyprland_application_monitor_tests
        PRIVATE GTest::gtest GTest::gtest_main
    )
    realmheart_register_test(realmheart_hyprland_application_monitor_tests)

    add_executable(
        realmheart_hyprland_session_tests
        tests/HyprlandSessionTests.cpp
        src/core/Command.cpp
        src/services/HyprlandSession.cpp
    )
    target_link_libraries(
        realmheart_hyprland_session_tests
        PRIVATE GTest::gtest GTest::gtest_main
    )
    realmheart_register_test(realmheart_hyprland_session_tests)

    add_executable(realmheart_keep_awake_tests tests/KeepAwakeTests.cpp src/core/Command.cpp src/services/KeepAwake.cpp)
    realmheart_register_test(realmheart_keep_awake_tests)

    add_executable(
        realmheart_launcher_service_command_tests
        tests/LauncherServiceCommandTests.cpp
        src/core/Command.cpp
        src/services/LauncherService.cpp
        src/services/HyprlandApplicationMonitor.cpp
        src/services/HyprlandEventMonitor.cpp
        src/services/HyprlandSession.cpp
    )
    target_compile_definitions(realmheart_launcher_service_command_tests PRIVATE
        REALMHEART_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    )
    target_link_libraries(realmheart_launcher_service_command_tests PRIVATE
        GTest::gtest
        GTest::gtest_main
        PkgConfig::GIO
        PkgConfig::GTK4
    )
    realmheart_register_test(realmheart_launcher_service_command_tests)

    add_executable(
        realmheart_launcher_service_tests
        tests/LauncherServiceTests.cpp
        src/core/Command.cpp
        src/services/LauncherService.cpp
        src/services/HyprlandApplicationMonitor.cpp
        src/services/HyprlandEventMonitor.cpp
        src/services/HyprlandSession.cpp
    )
    target_link_libraries(realmheart_launcher_service_tests PRIVATE GTest::gtest GTest::gtest_main PkgConfig::GIO)
    realmheart_register_test(realmheart_launcher_service_tests)

    add_executable(realmheart_fuzzel_emoji_script_tests
        tests/FuzzelEmojiScriptTests.cpp
        src/core/Command.cpp
        src/services/LauncherService.cpp
        src/services/HyprlandApplicationMonitor.cpp
        src/services/HyprlandEventMonitor.cpp
        src/services/HyprlandSession.cpp
    )
    target_compile_definitions(realmheart_fuzzel_emoji_script_tests PRIVATE
        REALMHEART_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    )
    target_link_libraries(realmheart_fuzzel_emoji_script_tests PRIVATE GTest::gtest GTest::gtest_main PkgConfig::GIO)
    realmheart_register_test(realmheart_fuzzel_emoji_script_tests)

    add_test(
        NAME realmheart_hypr_config_installer_tests
        COMMAND bash ${CMAKE_SOURCE_DIR}/tests/HyprConfigInstallerTests.sh ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(realmheart_hypr_config_installer_tests PROPERTIES TIMEOUT 20)

    add_test(
        NAME realmheart_eventd_autostart_tests
        COMMAND bash ${CMAKE_SOURCE_DIR}/tests/EventDaemonAutostartTests.sh ${CMAKE_SOURCE_DIR}
    )
    set_tests_properties(realmheart_eventd_autostart_tests PROPERTIES TIMEOUT 20)

    add_executable(realmheart_emoji_fallback_tests
        tests/EmojiDataFallbackTests.cpp
    )
    target_link_libraries(realmheart_emoji_fallback_tests PRIVATE GTest::gtest GTest::gtest_main PkgConfig::GIO)
    realmheart_register_test(realmheart_emoji_fallback_tests)

    add_executable(realmheart_matugen_parser_tests tests/MatugenParserTests.cpp src/services/MatugenParser.cpp src/services/ThemeService.cpp)
    realmheart_register_test(realmheart_matugen_parser_tests)

    add_executable(realmheart_night_light_tests tests/NightLightTests.cpp src/core/Command.cpp src/services/NightLight.cpp src/services/SessionManager.cpp)
    realmheart_register_test(realmheart_night_light_tests)

    add_executable(realmheart_notes_tests tests/NotesServiceTests.cpp src/services/NotesService.cpp)
    realmheart_register_test(realmheart_notes_tests)

    add_executable(realmheart_companion_behaviour_tests
        tests/CompanionBehaviourCoreTests.cpp
        src/services/companion/BehaviourCore.cpp
        src/services/companion/ReflexMatcher.cpp)
    realmheart_register_test(realmheart_companion_behaviour_tests)

    add_executable(realmheart_gateway_protocol_tests
        tests/GatewayProtocolTests.cpp
        src/services/companion/GatewayProtocol.cpp)
    target_link_libraries(realmheart_gateway_protocol_tests PRIVATE PkgConfig::GIO)
    realmheart_register_test(realmheart_gateway_protocol_tests)

    add_executable(realmheart_session_bridge_tests
        tests/SessionBridgeTests.cpp
        src/services/companion/SessionBridge.cpp
        src/services/companion/GatewayProtocol.cpp)
    target_link_libraries(realmheart_session_bridge_tests PRIVATE PkgConfig::GIO Threads::Threads)
    realmheart_register_test(realmheart_session_bridge_tests)

    add_executable(realmheart_panel_document_tests
        tests/PanelDocumentTests.cpp
        src/services/companion/PanelDocument.cpp
        src/services/companion/GatewayProtocol.cpp)
    target_link_libraries(realmheart_panel_document_tests PRIVATE PkgConfig::GIO)
    realmheart_register_test(realmheart_panel_document_tests)

    add_executable(realmheart_capture_context_tests
        tests/CaptureContextTests.cpp)
    realmheart_register_test(realmheart_capture_context_tests)

    add_executable(realmheart_cursor_evader_tests
        tests/CursorEvaderTests.cpp
        src/services/companion/CursorEvader.cpp)
    realmheart_register_test(realmheart_cursor_evader_tests)

    add_executable(realmheart_voice_config_tests
        tests/VoiceConfigTests.cpp
        src/services/companion/VoiceConfig.cpp
        src/services/companion/GatewayProtocol.cpp)
    target_link_libraries(realmheart_voice_config_tests PRIVATE PkgConfig::GIO)
    realmheart_register_test(realmheart_voice_config_tests)

    add_executable(realmheart_voice_engines_tests
        tests/VoiceEnginesTests.cpp
        src/services/companion/VoiceEngines.cpp
        src/services/companion/VoiceConfig.cpp
        src/services/companion/GatewayProtocol.cpp
        src/core/Command.cpp)
    target_link_libraries(realmheart_voice_engines_tests PRIVATE PkgConfig::GIO Threads::Threads)
    realmheart_register_test(realmheart_voice_engines_tests)

    add_executable(realmheart_voice_setup_tests
        tests/VoiceSetupTests.cpp
        src/services/companion/VoiceSetup.cpp
        src/services/companion/VoiceConfig.cpp
        src/services/companion/GatewayProtocol.cpp
        src/core/Command.cpp)
    target_link_libraries(realmheart_voice_setup_tests PRIVATE PkgConfig::GIO Threads::Threads)
    realmheart_register_test(realmheart_voice_setup_tests)

    add_executable(realmheart_voice_vad_tests
        tests/VoiceVadTests.cpp
        src/services/companion/VoiceVad.cpp)
    realmheart_register_test(realmheart_voice_vad_tests)

    add_executable(realmheart_live_memory_tests
        tests/LiveMemoryStoreTests.cpp
        src/services/companion/LiveMemoryStore.cpp
        src/services/companion/VoiceConfig.cpp
        src/services/companion/GatewayProtocol.cpp)
    target_link_libraries(realmheart_live_memory_tests PRIVATE PkgConfig::GIO)
    realmheart_register_test(realmheart_live_memory_tests)

    add_executable(realmheart_gemini_live_tests
        tests/GeminiLiveClientTests.cpp
        src/services/companion/GeminiLiveClient.cpp
        src/services/companion/VoiceEngines.cpp
        src/services/companion/VoiceConfig.cpp
        src/services/companion/GatewayProtocol.cpp
        src/core/Command.cpp)
    target_link_libraries(realmheart_gemini_live_tests PRIVATE PkgConfig::GIO Threads::Threads)
    realmheart_register_test(realmheart_gemini_live_tests)

    add_executable(realmheart_live_session_tests
        tests/LiveSessionControllerTests.cpp
        src/services/companion/LiveSessionController.cpp
        src/services/companion/GeminiLiveClient.cpp
        src/services/companion/LiveMemoryStore.cpp
        src/services/companion/SessionBridge.cpp
        src/services/companion/VoiceEngines.cpp
        src/services/companion/VoiceConfig.cpp
        src/services/companion/GatewayProtocol.cpp
        src/core/Command.cpp)
    target_link_libraries(realmheart_live_session_tests PRIVATE PkgConfig::GIO Threads::Threads)
    realmheart_register_test(realmheart_live_session_tests)

    add_executable(realmheart_live_summary_tests
        tests/LiveSummaryServiceTests.cpp
        src/services/companion/LiveSummaryService.cpp
        src/services/companion/LiveMemoryStore.cpp
        src/services/companion/SessionBridge.cpp
        src/services/companion/VoiceConfig.cpp
        src/services/companion/VoiceEngines.cpp
        src/services/companion/GatewayProtocol.cpp
        src/core/Command.cpp)
    target_link_libraries(realmheart_live_summary_tests PRIVATE PkgConfig::GIO Threads::Threads)
    realmheart_register_test(realmheart_live_summary_tests)

    add_executable(realmheart_live_profile_tests
        tests/LiveProfileServiceTests.cpp
        src/services/companion/LiveProfileService.cpp
        src/services/companion/LiveSummaryService.cpp
        src/services/companion/LiveMemoryStore.cpp
        src/services/companion/SessionBridge.cpp
        src/services/companion/VoiceConfig.cpp
        src/services/companion/VoiceEngines.cpp
        src/services/companion/GatewayProtocol.cpp
        src/core/Command.cpp)
    target_link_libraries(realmheart_live_profile_tests PRIVATE PkgConfig::GIO Threads::Threads)
    realmheart_register_test(realmheart_live_profile_tests)

    add_executable(realmheart_notification_tests tests/NotificationsTests.cpp src/services/Notifications.cpp)
    realmheart_register_test(realmheart_notification_tests)

    add_executable(realmheart_notification_server_tests tests/NotificationServerTests.cpp src/services/NotificationServer.cpp src/services/Notifications.cpp)
    realmheart_register_test(realmheart_notification_server_tests)

    add_executable(realmheart_notification_daemon_tests tests/NotificationDaemonTests.cpp src/services/NotificationServer.cpp src/services/Notifications.cpp src/services/NotificationDaemon.cpp)
    target_compile_definitions(realmheart_notification_daemon_tests PRIVATE REALMHEART_VERSION="${PROJECT_VERSION}")
    target_link_libraries(realmheart_notification_daemon_tests PRIVATE PkgConfig::GIO)
    realmheart_register_dbus_test(realmheart_notification_daemon_tests)

    add_executable(
        realmheart_right_sidebar_integration_tests
        tests/RightSidebarIntegrationTests.cpp
        src/ui/sidebar/SidebarPreferences.cpp
        src/services/RightSidebarServices.cpp
        src/services/Audio.cpp
        src/services/Bluetooth.cpp
        src/services/Brightness.cpp
        src/services/GameMode.cpp
        src/services/KeepAwake.cpp
        src/services/NightLight.cpp
        src/services/Notifications.cpp
        src/services/PowerProfiles.cpp
        src/services/Wifi.cpp
        src/core/Command.cpp
    )
    target_link_libraries(realmheart_right_sidebar_integration_tests PRIVATE PkgConfig::GIO)
    realmheart_register_test(realmheart_right_sidebar_integration_tests)

    add_executable(realmheart_power_profiles_tests tests/PowerProfilesTests.cpp src/core/Command.cpp src/services/PowerProfiles.cpp)
    realmheart_register_test(realmheart_power_profiles_tests)

    add_executable(
        realmheart_power_menu_confirmation_tests
        tests/PowerMenuConfirmationTests.cpp
        src/ui/powermenu/PowerMenuConfirmation.cpp
    )
    realmheart_register_test(realmheart_power_menu_confirmation_tests)

    add_executable(
        realmheart_power_menu_layout_tests
        tests/PowerMenuLayoutTests.cpp
        src/ui/powermenu/PowerMenuLayout.cpp
    )
    realmheart_register_test(realmheart_power_menu_layout_tests)

    add_executable(
        realmheart_power_menu_video_state_tests
        tests/PowerMenuVideoStateTests.cpp
        src/ui/powermenu/PowerMenuVideoState.cpp
    )
    target_compile_definitions(realmheart_power_menu_video_state_tests PRIVATE
        REALMHEART_TEST_POWER_MENU_ROOT="${CMAKE_SOURCE_DIR}/assets/power-menu"
    )
    realmheart_register_test(realmheart_power_menu_video_state_tests)

    add_executable(
        realmheart_power_menu_media_geometry_tests
        tests/PowerMenuMediaGeometryTests.cpp
    )
    realmheart_register_test(realmheart_power_menu_media_geometry_tests)

    add_executable(realmheart_session_manager_tests tests/SessionManagerTests.cpp src/core/Command.cpp src/services/SessionManager.cpp)
    realmheart_register_test(realmheart_session_manager_tests)

    add_executable(
        realmheart_power_menu_process_tests
        tests/PowerMenuProcessTests.cpp
        src/ui/powermenu/PowerMenuProcess.cpp
    )
    target_link_libraries(realmheart_power_menu_process_tests PRIVATE PkgConfig::GIO)
    realmheart_register_test(realmheart_power_menu_process_tests)

    add_executable(
        realmheart_power_menu_contract_tests
        tests/PowerMenuContractsTests.cpp
    )
    realmheart_register_test(realmheart_power_menu_contract_tests)

    add_executable(realmheart_shell_state_tests tests/ShellStateTests.cpp)
    realmheart_register_test(realmheart_shell_state_tests)

    add_executable(realmheart_theme_service_tests tests/ThemeServiceTests.cpp src/services/ThemeService.cpp)
    realmheart_register_test(realmheart_theme_service_tests)

    # Rotation settings: versioned, atomic, env-overridable, and off by default.
    add_executable(
        realmheart_wallpaper_rotation_settings_tests
        tests/WallpaperRotationSettingsTests.cpp
        src/services/WallpaperRotationSettings.cpp
        src/core/Command.cpp
    )
    target_link_libraries(
        realmheart_wallpaper_rotation_settings_tests
        PRIVATE
        PkgConfig::GIO
        GTest::gtest
        GTest::gtest_main
    )
    realmheart_register_test(realmheart_wallpaper_rotation_settings_tests)

    # Rotation selection policy: the one place the weighted-pool rules live.
    add_executable(
        realmheart_wallpaper_rotator_tests
        tests/WallpaperRotatorTests.cpp
        src/services/WallpaperRotator.cpp
        src/services/WallpaperLibraryIndex.cpp
        src/services/WallpaperDiscovery.cpp
        src/services/WallpaperRotationSettings.cpp
        src/core/Command.cpp
    )
    target_link_libraries(
        realmheart_wallpaper_rotator_tests
        PRIVATE
        PkgConfig::GIO
        PkgConfig::GDK_PIXBUF
        GTest::gtest
        GTest::gtest_main
    )
    realmheart_register_test(realmheart_wallpaper_rotator_tests)

    # The unified wallpaper library: roots, cheap classification, pools, and the
    # renderer's authority over what a source is.
    add_executable(
        realmheart_wallpaper_library_index_tests
        tests/WallpaperLibraryIndexTests.cpp
        src/services/WallpaperLibraryIndex.cpp
        src/services/WallpaperDiscovery.cpp
        src/core/Command.cpp
    )
    target_link_libraries(
        realmheart_wallpaper_library_index_tests
        PRIVATE
        PkgConfig::GIO
        PkgConfig::GDK_PIXBUF
        GTest::gtest
        GTest::gtest_main
    )
    realmheart_register_test(realmheart_wallpaper_library_index_tests)

    # Live wallpaper poster frames: the palette source that makes a video
    # themable (BUG-3), and the selector's preview source.
    add_executable(
        realmheart_wallpaper_poster_cache_tests
        tests/WallpaperPosterCacheTests.cpp
        src/core/Command.cpp
        src/services/WallpaperPosterCache.cpp
    )
    if(REALMHEART_HAVE_LIVE_WALLPAPER)
        target_compile_definitions(
            realmheart_wallpaper_poster_cache_tests
            PRIVATE
            REALMHEART_HAVE_LIVE_WALLPAPER=1
        )
    endif()
    target_link_libraries(
        realmheart_wallpaper_poster_cache_tests
        PRIVATE
        PkgConfig::GIO
        PkgConfig::GDK_PIXBUF
        GTest::gtest
        GTest::gtest_main
    )
    realmheart_register_test(realmheart_wallpaper_poster_cache_tests)

    add_executable(realmheart_ui_foundation_tests
        tests/UiFoundationTests.cpp
        src/ui/AssetResolver.cpp
        src/ui/ImageFileFilters.cpp
        src/ui/LayerSurface.cpp
        src/ui/ThemeStyles.cpp
        src/ui/styles/CssModuleLoader.cpp
        src/services/ThemeService.cpp
    )
    target_compile_definitions(realmheart_ui_foundation_tests PRIVATE
        REALMHEART_TEST_ASSET_DIR="${CMAKE_SOURCE_DIR}/assets/Realmheart-Icons"
        REALMHEART_INSTALL_ASSET_DIR="${CMAKE_INSTALL_FULL_DATADIR}/realmheart/assets"
        REALMHEART_SOURCE_ASSET_DIR="${CMAKE_SOURCE_DIR}/assets"
        REALMHEART_INSTALL_STYLE_DIR="${CMAKE_INSTALL_FULL_DATADIR}/realmheart/styles"
        REALMHEART_SOURCE_STYLE_DIR="${CMAKE_SOURCE_DIR}/styles"
    )
    target_link_libraries(realmheart_ui_foundation_tests PRIVATE PkgConfig::GTK4 PkgConfig::GTK4_LAYER_SHELL)
    realmheart_register_test(realmheart_ui_foundation_tests)

    add_executable(realmheart_utility_manager_tests
        tests/UtilityManagerTests.cpp
        src/core/Command.cpp
        src/services/UtilityManager.cpp
        src/services/WallpaperService.cpp
        src/services/WallpaperPosterCache.cpp
        src/services/ThemeService.cpp
        src/services/MatugenParser.cpp
        src/ui/AssetResolver.cpp
    )
    target_compile_definitions(realmheart_utility_manager_tests PRIVATE
        REALMHEART_INSTALL_ASSET_DIR="${CMAKE_INSTALL_FULL_DATADIR}/realmheart/assets"
        REALMHEART_SOURCE_ASSET_DIR="${CMAKE_SOURCE_DIR}/assets"
    )
    target_link_libraries(realmheart_utility_manager_tests PRIVATE PkgConfig::GIO)
    realmheart_register_test(realmheart_utility_manager_tests)

    add_executable(realmheart_vertical_bar_model_tests tests/VerticalBarModelTests.cpp src/ui/bar/VerticalBarModel.cpp)
    realmheart_register_test(realmheart_vertical_bar_model_tests)

    add_executable(realmheart_workspace_window_tracker_tests
        tests/WorkspaceWindowTrackerTests.cpp
        src/ui/bar/WorkspaceWindowTracker.cpp
    )
    realmheart_register_test(realmheart_workspace_window_tracker_tests)

    add_executable(realmheart_system_monitor_service_tests
        tests/SystemMonitorServiceTests.cpp
        src/services/SystemMonitorService.cpp
    )
    realmheart_register_test(realmheart_system_monitor_service_tests)

    add_executable(realmheart_media_art_loader_tests
        tests/MediaArtLoaderTests.cpp
        src/core/Command.cpp
        src/ui/bar/MediaArtLoader.cpp
    )
    realmheart_register_test(realmheart_media_art_loader_tests)

    add_executable(realmheart_wallpaper_backend_tests tests/WallpaperBackendTests.cpp src/ui/wallpaper/WallpaperBackend.cpp)
    realmheart_register_test(realmheart_wallpaper_backend_tests)

    # Renderer policy contracts that can be exercised without a Wayland/EGL
    # context. These lock the static idle invariant and the static decode
    # geometry before the runtime-source refactor.
    add_executable(
        realmheart_wallpaper_scheduling_tests
        tests/WallpaperSchedulingTests.cpp
    )
    target_link_libraries(
        realmheart_wallpaper_scheduling_tests
        PRIVATE
        GTest::gtest
        GTest::gtest_main
    )
    realmheart_register_test(realmheart_wallpaper_scheduling_tests)

    add_executable(
        realmheart_wallpaper_static_decode_plan_tests
        tests/WallpaperStaticDecodePlanTests.cpp
    )
    target_link_libraries(
        realmheart_wallpaper_static_decode_plan_tests
        PRIVATE
        GTest::gtest
        GTest::gtest_main
    )
    realmheart_register_test(realmheart_wallpaper_static_decode_plan_tests)

    # Media classification. The FFmpeg-backed half of the probe only exists in a
    # live-capable build, so the target (and its tests) follow the same option.
    add_executable(
        realmheart_wallpaper_media_probe_tests
        tests/WallpaperMediaProbeTests.cpp
        src/wallpaper-native/source/WallpaperMediaProbe.cpp
    )
    target_compile_definitions(
        realmheart_wallpaper_media_probe_tests
        PRIVATE
        REALMHEART_TEST_PROBE_IMAGE="${CMAKE_SOURCE_DIR}/assets/Realmheart-Icons/realmheart-icon.png"
    )
    if(REALMHEART_HAVE_LIVE_WALLPAPER)
        target_compile_definitions(
            realmheart_wallpaper_media_probe_tests
            PRIVATE
            REALMHEART_HAVE_LIVE_WALLPAPER=1
        )
        target_link_libraries(
            realmheart_wallpaper_media_probe_tests
            PRIVATE
            PkgConfig::GDK_PIXBUF
            PkgConfig::REALMHEART_AVFORMAT
            PkgConfig::REALMHEART_AVCODEC
            PkgConfig::REALMHEART_AVUTIL
            PkgConfig::REALMHEART_SWSCALE
            GTest::gtest
            GTest::gtest_main
        )
    else()
        target_link_libraries(
            realmheart_wallpaper_media_probe_tests
            PRIVATE
            PkgConfig::GDK_PIXBUF
            GTest::gtest
            GTest::gtest_main
        )
        message(STATUS "Wallpaper media probe tests: built without live video classification")
    endif()
    realmheart_register_test(realmheart_wallpaper_media_probe_tests)

    # Decoded frame queue. Pure logic: no FFmpeg, no media, no Wayland.
    add_executable(
        realmheart_wallpaper_video_frame_queue_tests
        tests/WallpaperVideoFrameQueueTests.cpp
        src/wallpaper-native/video/VideoFrameQueue.cpp
    )
    target_link_libraries(
        realmheart_wallpaper_video_frame_queue_tests
        PRIVATE
        GTest::gtest
        GTest::gtest_main
    )
    realmheart_register_test(realmheart_wallpaper_video_frame_queue_tests)

    # FFmpeg decoder. Registered like the renderer's live support: the tests
    # cover the "not compiled in" behaviour either way.
    add_executable(
        realmheart_wallpaper_video_decoder_tests
        tests/WallpaperVideoDecoderTests.cpp
        src/wallpaper-native/video/VideoDecoder.cpp
    )
    if(REALMHEART_HAVE_LIVE_WALLPAPER)
        target_compile_definitions(
            realmheart_wallpaper_video_decoder_tests
            PRIVATE
            REALMHEART_HAVE_LIVE_WALLPAPER=1
        )
        target_link_libraries(
            realmheart_wallpaper_video_decoder_tests
            PRIVATE
            PkgConfig::REALMHEART_AVFORMAT
            PkgConfig::REALMHEART_AVCODEC
            PkgConfig::REALMHEART_AVUTIL
            PkgConfig::REALMHEART_SWSCALE
        )
    endif()
    target_link_libraries(
        realmheart_wallpaper_video_decoder_tests
        PRIVATE
        GTest::gtest
        GTest::gtest_main
    )
    realmheart_register_test(realmheart_wallpaper_video_decoder_tests)

    # Frame scheduler: pure presentation-timing policy, no FFmpeg, no Wayland.
    add_executable(
        realmheart_wallpaper_frame_scheduler_tests
        tests/WallpaperFrameSchedulerTests.cpp
        src/wallpaper-native/video/FrameScheduler.cpp
    )
    target_link_libraries(
        realmheart_wallpaper_frame_scheduler_tests
        PRIVATE
        GTest::gtest
        GTest::gtest_main
    )
    realmheart_register_test(realmheart_wallpaper_frame_scheduler_tests)

    # Source sharing across outputs: one decoder per wallpaper identity.
    add_executable(
        realmheart_wallpaper_source_registry_tests
        tests/WallpaperSourceRegistryTests.cpp
        src/wallpaper-native/source/RuntimeSourceRegistry.cpp
    )
    target_link_libraries(
        realmheart_wallpaper_source_registry_tests
        PRIVATE
        GTest::gtest
        GTest::gtest_main
    )
    realmheart_register_test(realmheart_wallpaper_source_registry_tests)

    # YUV sampling and the shared crossfade program. Needs a GL context for the
    # upload and the readback, which EGL provides headlessly through Mesa's
    # software renderer.
    add_executable(
        realmheart_wallpaper_yuv_frame_tests
        tests/WallpaperYuvFrameTests.cpp
        src/wallpaper-native/gpu/CpuUploadFrameImporter.cpp
        src/wallpaper-native/gpu/WallpaperShaders.cpp
        src/wallpaper-native/gpu/YuvColorimetry.cpp
    )
    if(REALMHEART_HAVE_LIVE_WALLPAPER)
        target_compile_definitions(
            realmheart_wallpaper_yuv_frame_tests
            PRIVATE
            REALMHEART_HAVE_LIVE_WALLPAPER=1
        )
        target_sources(
            realmheart_wallpaper_yuv_frame_tests
            PRIVATE
            src/wallpaper-native/video/VideoDecoder.cpp
        )
        target_link_libraries(
            realmheart_wallpaper_yuv_frame_tests
            PRIVATE
            PkgConfig::REALMHEART_AVFORMAT
            PkgConfig::REALMHEART_AVCODEC
            PkgConfig::REALMHEART_AVUTIL
            PkgConfig::REALMHEART_SWSCALE
        )
    endif()
    target_link_libraries(
        realmheart_wallpaper_yuv_frame_tests
        PRIVATE
        PkgConfig::EGL
        PkgConfig::GLESV2
        GTest::gtest
        GTest::gtest_main
    )
    realmheart_register_test(realmheart_wallpaper_yuv_frame_tests)

    # Live wallpaper source lifecycle: prepare/start/stop across a re-apply of
    # the wallpaper that is already playing. Needs a GL context for the frame
    # upload, which EGL provides headlessly through Mesa's software renderer.
    add_executable(
        realmheart_wallpaper_video_source_tests
        tests/WallpaperVideoSourceTests.cpp
        src/wallpaper-native/source/VideoWallpaperSource.cpp
        src/wallpaper-native/gpu/CpuUploadFrameImporter.cpp
        src/wallpaper-native/video/VideoDecodeCoordinator.cpp
        src/wallpaper-native/video/VideoFrameQueue.cpp
        src/wallpaper-native/video/FrameScheduler.cpp
        src/wallpaper-native/video/WallpaperVideoStats.cpp
    )
    target_link_libraries(
        realmheart_wallpaper_video_source_tests
        PRIVATE
        PkgConfig::EGL
        PkgConfig::GLESV2
        GTest::gtest
        GTest::gtest_main
    )
    if(REALMHEART_HAVE_LIVE_WALLPAPER)
        target_compile_definitions(
            realmheart_wallpaper_video_source_tests
            PRIVATE
            REALMHEART_HAVE_LIVE_WALLPAPER=1
        )
        target_sources(
            realmheart_wallpaper_video_source_tests
            PRIVATE
            src/wallpaper-native/video/VideoDecoder.cpp
        )
        target_link_libraries(
            realmheart_wallpaper_video_source_tests
            PRIVATE
            PkgConfig::REALMHEART_AVFORMAT
            PkgConfig::REALMHEART_AVCODEC
            PkgConfig::REALMHEART_AVUTIL
            PkgConfig::REALMHEART_SWSCALE
        )
    endif()
    realmheart_register_test(realmheart_wallpaper_video_source_tests)

    # Live wallpaper counters. Pure formatting, so the STATS contract is locked
    # down without a compositor.
    add_executable(
        realmheart_wallpaper_video_stats_tests
        tests/WallpaperVideoStatsTests.cpp
        src/wallpaper-native/video/WallpaperVideoStats.cpp
    )

    target_link_libraries(
        realmheart_wallpaper_video_stats_tests
        PRIVATE
        GTest::gtest
        GTest::gtest_main
    )
    realmheart_register_test(realmheart_wallpaper_video_stats_tests)

    # Decode wakeup channel and the CPU frame importer. The importer needs a GL
    # context, which EGL provides headlessly through Mesa's software renderer.
    add_executable(
        realmheart_wallpaper_video_decode_coordinator_tests
        tests/WallpaperVideoDecodeCoordinatorTests.cpp
        src/wallpaper-native/video/VideoDecodeCoordinator.cpp
    )
    target_link_libraries(
        realmheart_wallpaper_video_decode_coordinator_tests
        PRIVATE
        GTest::gtest
        GTest::gtest_main
    )
    realmheart_register_test(realmheart_wallpaper_video_decode_coordinator_tests)

    add_executable(
        realmheart_wallpaper_cpu_frame_importer_tests
        tests/WallpaperCpuFrameImporterTests.cpp
        src/wallpaper-native/gpu/CpuUploadFrameImporter.cpp
    )
    target_link_libraries(
        realmheart_wallpaper_cpu_frame_importer_tests
        PRIVATE
        PkgConfig::EGL
        PkgConfig::GLESV2
        GTest::gtest
        GTest::gtest_main
    )
    realmheart_register_test(realmheart_wallpaper_cpu_frame_importer_tests)

    add_executable(
        realmheart_native_wallpaper_lifecycle_tests
        tests/NativeWallpaperLifecycleTests.cpp
        src/ui/wallpaper/NativeWallpaperBackend.cpp
    )
    # This renderer is a deterministic fixture process for the native
    # wallpaper lifecycle test and is not itself a CTest entry.
    add_executable(
        realmheart_native_wallpaper_test_renderer
        tests/FakeNativeWallpaperRenderer.cpp
    )
    target_include_directories(
        realmheart_native_wallpaper_test_renderer
        PRIVATE
        src
    )
    target_compile_options(
        realmheart_native_wallpaper_test_renderer
        PRIVATE
        ${REALMHEART_WARNING_FLAGS}
    )
    target_include_directories(
        realmheart_native_wallpaper_lifecycle_tests
        PRIVATE
        src
    )
    target_compile_definitions(
        realmheart_native_wallpaper_lifecycle_tests
        PRIVATE
        REALMHEART_TEST_NATIVE_WALLPAPER_RENDERER="$<TARGET_FILE:realmheart_native_wallpaper_test_renderer>"
    )
    target_link_libraries(
        realmheart_native_wallpaper_lifecycle_tests
        PRIVATE
        PkgConfig::GIO
        GTest::gtest
        GTest::gtest_main
    )
    add_dependencies(
        realmheart_native_wallpaper_lifecycle_tests
        realmheart_native_wallpaper_test_renderer
    )
    realmheart_register_test(realmheart_native_wallpaper_lifecycle_tests)

    add_executable(
        realmheart_wallpaper_service_tests
        tests/WallpaperServiceTests.cpp
        src/services/WallpaperService.cpp
        src/core/Command.cpp
        src/ui/AssetResolver.cpp
    )
    target_compile_definitions(realmheart_wallpaper_service_tests PRIVATE
        REALMHEART_INSTALL_ASSET_DIR="${CMAKE_INSTALL_FULL_DATADIR}/realmheart/assets"
        REALMHEART_SOURCE_ASSET_DIR="${CMAKE_SOURCE_DIR}/assets"
    )
    target_link_libraries(realmheart_wallpaper_service_tests PRIVATE GTest::gtest GTest::gtest_main)
    realmheart_register_test(realmheart_wallpaper_service_tests)

    add_executable(
        realmheart_wallpaper_transaction_tests
        tests/WallpaperTransactionTests.cpp
        src/ui/wallpaper/WallpaperTransaction.cpp
    )
    target_link_libraries(realmheart_wallpaper_transaction_tests PRIVATE GTest::gtest GTest::gtest_main)
    realmheart_register_test(realmheart_wallpaper_transaction_tests)

    add_executable(
        realmheart_wallpaper_startup_plan_tests
        tests/WallpaperStartupPlanTests.cpp
        src/ui/wallpaper/WallpaperStartupPlan.cpp
    )
    target_link_libraries(
        realmheart_wallpaper_startup_plan_tests
        PRIVATE
        GTest::gtest
        GTest::gtest_main
    )
    realmheart_register_test(realmheart_wallpaper_startup_plan_tests)

    add_executable(
        realmheart_wallpaper_controller_tests
        tests/WallpaperControllerTests.cpp
        src/ui/wallpaper/WallpaperController.cpp
        src/ui/wallpaper/WallpaperBackend.cpp
        src/ui/wallpaper/WallpaperSurface.cpp
        src/ui/wallpaper/GtkWallpaperBackend.cpp
        src/ui/wallpaper/NativeWallpaperBackend.cpp
        src/ui/LayerSurface.cpp
        src/core/TaskExecutor.cpp
    )
    target_link_libraries(
        realmheart_wallpaper_controller_tests
        PRIVATE
        PkgConfig::GTK4
        PkgConfig::GTK4_LAYER_SHELL
        PkgConfig::GDK_PIXBUF
        GTest::gtest
        GTest::gtest_main
    )
    realmheart_register_test(realmheart_wallpaper_controller_tests)

    add_executable(realmheart_mana_cores_selector_tests tests/ManaCoresSelectorTests.cpp src/mana_core/ThumbnailCache.cpp src/mana_core/ManaCoresSelector.cpp src/mana_core/ManaCoresLayout.cpp src/mana_core/WallpaperLibrary.cpp src/services/WallpaperPosterCache.cpp src/services/WallpaperDiscovery.cpp src/ui/LayerSurface.cpp src/effects/core/ShaderSource.cpp src/core/TaskExecutor.cpp src/core/Command.cpp)
    target_link_libraries(realmheart_mana_cores_selector_tests PRIVATE PkgConfig::GTK4 PkgConfig::GTK4_LAYER_SHELL PkgConfig::GDK_PIXBUF PkgConfig::EPOXY GTest::gtest GTest::gtest_main)
    realmheart_register_test(realmheart_mana_cores_selector_tests)

    add_executable(realmheart_mana_cores_layout_tests tests/ManaCoresLayoutTests.cpp src/mana_core/ManaCoresLayout.cpp)
    target_link_libraries(realmheart_mana_cores_layout_tests PRIVATE GTest::gtest GTest::gtest_main)
    realmheart_register_test(realmheart_mana_cores_layout_tests)

    add_executable(
        realmheart_wallpaper_library_tests
        tests/WallpaperLibraryTests.cpp
        src/mana_core/WallpaperLibrary.cpp
        src/services/WallpaperDiscovery.cpp
    )
    target_link_libraries(realmheart_wallpaper_library_tests PRIVATE PkgConfig::GDK_PIXBUF GTest::gtest GTest::gtest_main)
    realmheart_register_test(realmheart_wallpaper_library_tests)

    add_executable(realmheart_wifi_tests tests/WifiTests.cpp src/core/Command.cpp src/services/Wifi.cpp)
    realmheart_register_test(realmheart_wifi_tests)
endif()
