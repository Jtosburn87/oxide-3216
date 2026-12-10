cmake_minimum_required(VERSION 3.22)

# macOS 11 (Big Sur) and later; build-mac.sh makes a universal binary (Apple silicon + Intel).
# Has to come before project().
set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING "Oldest macOS the app runs on")

project(Oxide3216 VERSION 0.1.13 LANGUAGES C CXX)

# Beta builds: bump the version above with each set of changes. The label is what the app and the zip show.
set(OXIDE_VERSION_LABEL "${PROJECT_VERSION}-beta")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Static MSVC runtime: the .exe runs on another PC without a VC++ redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

include(FetchContent)
set(FETCHCONTENT_QUIET OFF)
FetchContent_Declare(JUCE
    GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
    GIT_TAG        8.0.8
    GIT_SHALLOW    TRUE
    GIT_PROGRESS   TRUE)
FetchContent_MakeAvailable(JUCE)

# Steinberg ASIO SDK (licensed separately, not in git). See BRIEF.md. Windows only.
if(WIN32)
    set(ASIO_SDK_DIR "${CMAKE_SOURCE_DIR}/sdk/ASIOSDK" CACHE PATH "Folder containing the ASIO SDK (with common/iasiodrv.h)")
    if(NOT EXISTS "${ASIO_SDK_DIR}/common/iasiodrv.h")
        message(FATAL_ERROR
            "ASIO SDK not found. Download it from https://www.steinberg.net/developers/ "
            "and unzip it so that ${ASIO_SDK_DIR}/common/iasiodrv.h exists.")
    endif()
endif()

# Code shared by the app and the tests. JUCE modules are compiled once, into this
# library (linked PRIVATE); their include paths and defines are re-exported below.
add_library(Oxide3216Core STATIC
    Source/AraSlots.cpp
    Source/AudioEngine.cpp
    Source/Automation.cpp
    Source/AudioImport.cpp
    Source/BusCompressor.cpp
    Source/ChannelStrip.cpp
    Source/Dynamics.cpp
    Source/InsertChain.cpp
    Source/PluginManager.cpp
    Source/Session.cpp
    Source/StripLink.cpp
    Source/TapeFiles.cpp
    Source/Params.cpp
    Source/Scenes.cpp
    Source/PatchPresets.cpp
    Source/Tempo.cpp
    Source/MidiEngine.cpp
    Source/MidiOut.cpp
    Source/MidiControl.cpp
    Source/RemoteServer.cpp
    Source/TapeMachine.cpp)
target_include_directories(Oxide3216Core PUBLIC Source)
if(WIN32)
    target_include_directories(Oxide3216Core PUBLIC "${ASIO_SDK_DIR}/common")
    target_compile_definitions(Oxide3216Core PUBLIC JUCE_ASIO=1 JUCE_WASAPI=1)
elseif(UNIX AND NOT APPLE)
    # Linux: ALSA and JACK (PipeWire serves JACK clients too).
    target_compile_definitions(Oxide3216Core PUBLIC JUCE_ALSA=1 JUCE_JACK=1)
endif()
# Mac audio is Core Audio (always on). Audio Units are the usual Mac plugins, hosted next to VST3.
if(APPLE)
    target_compile_definitions(Oxide3216Core PUBLIC JUCE_PLUGINHOST_AU=1)
else()
    target_compile_definitions(Oxide3216Core PUBLIC JUCE_PLUGINHOST_AU=0)
endif()
# Celemony ARA SDK (Apache 2.0), for the Tape Machine window's ARA slots: clone it into sdk/ARA_SDK. Without it Oxide
# builds as ever, with no ARA.
option(OXIDE_ARA "Host ARA plugins, if the ARA SDK is there" ON)
if(OXIDE_ARA AND EXISTS "${CMAKE_SOURCE_DIR}/sdk/ARA_SDK/ARA_API/ARAInterface.h")
    juce_set_ara_sdk_path("${CMAKE_SOURCE_DIR}/sdk/ARA_SDK")
    target_include_directories(Oxide3216Core PUBLIC sdk/ARA_SDK sdk/ARA_SDK/ARA_API)
    target_compile_definitions(Oxide3216Core PUBLIC JUCE_PLUGINHOST_ARA=1)
endif()
target_compile_definitions(Oxide3216Core PUBLIC
    JUCE_PLUGINHOST_VST3=1
    JUCE_PLUGINHOST_LADSPA=0
    JUCE_PLUGINHOST_LV2=0
    JUCE_DIRECTSOUND=0
    JUCE_MODAL_LOOPS_PERMITTED=1
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0
    JUCE_USE_MP3AUDIOFORMAT=1
    JUCE_APPLICATION_NAME_STRING="Oxide-3216"
    JUCE_APPLICATION_VERSION_STRING="${OXIDE_VERSION_LABEL}")
target_link_libraries(Oxide3216Core
    PRIVATE
        juce::juce_audio_utils
        juce::juce_dsp
        juce::juce_gui_extra
        juce::juce_recommended_config_flags
        juce::juce_recommended_warning_flags)
target_include_directories(Oxide3216Core INTERFACE
    $<TARGET_PROPERTY:Oxide3216Core,INCLUDE_DIRECTORIES>)
target_compile_definitions(Oxide3216Core INTERFACE
    $<TARGET_PROPERTY:Oxide3216Core,COMPILE_DEFINITIONS>)

juce_add_gui_app(Oxide3216
    PRODUCT_NAME "Oxide-3216"
    COMPANY_NAME "LEFTNoiseAudio"
    COMPANY_COPYRIGHT "LEFTNoiseAudio"
    ICON_BIG "${CMAKE_SOURCE_DIR}/Resources/oxide-3216-icon.svg"
    VERSION ${PROJECT_VERSION}
    # macOS bundle. Without the microphone entry macOS gives the app silence on every input.
    BUNDLE_ID "com.oxide3216.Oxide3216"
    MICROPHONE_PERMISSION_ENABLED TRUE
    MICROPHONE_PERMISSION_TEXT "Oxide-3216 records from your audio interface's inputs.")

# JUCE writes the .exe's version info (version, company, copyright) once and never again, so an existing
# build folder kept 0.1.0. Removing it on every configure makes the next build write it from this file.
file(REMOVE "${CMAKE_CURRENT_BINARY_DIR}/Oxide3216_artefacts/JuceLibraryCode/Oxide3216_resources.rc")

target_sources(Oxide3216 PRIVATE
    Source/ImportAudioDialog.cpp
    Source/Main.cpp
    Source/MainComponent.cpp
    Source/PatchBay.cpp
    Source/PluginWindows.cpp
    Source/SectionWindow.cpp
    Source/ChannelStripWindow.cpp
    Source/CompressorPanel.cpp
    Source/SessionController.cpp
    Source/InsertsUI.cpp
    Source/RackWindow.cpp
    Source/BusCompWindow.cpp
    Source/MidiPage.cpp
    Source/TapeLanes.cpp
    Source/TempoPanel.cpp
    Source/ClickSettings.cpp
    Source/ExportDialogs.cpp
    Source/MeterBridge.cpp
    Source/TapeMachineWindow.cpp
    Source/EraseDialog.cpp
    Source/ShuttlePanel.cpp
    Source/SceneWindow.cpp
    Source/TalkbackSettings.cpp
    Source/CreditsWindow.cpp
    Source/AudioSettingsComponent.cpp
    Source/BusCompPanel.cpp
    Source/Cassette.cpp
    Source/ConsoleLookAndFeel.cpp
    Source/Desk.cpp
    Source/Widgets.cpp
    Source/MidiControlUI.cpp
    Source/Remote.cpp
    third_party/qrcodegen/qrcodegen.cpp)

target_link_libraries(Oxide3216 PRIVATE
    Oxide3216Core
    juce::juce_recommended_config_flags
    juce::juce_recommended_lto_flags
    juce::juce_recommended_warning_flags)

# Engine tests: feed synthetic audio through the engine, no audio device needed.
add_executable(EngineTests Tests/EngineTests.cpp)
target_link_libraries(EngineTests PRIVATE
    Oxide3216Core
    juce::juce_recommended_config_flags
    juce::juce_recommended_warning_flags)

# The Oxide 3216 logo, drawn in the top bar.
# The Wi-Fi remote's web page (served by the app itself) is in here too.
juce_add_binary_data(Oxide3216Assets SOURCES Resources/oxide-3216-logo.svg Resources/remote.html)
target_link_libraries(Oxide3216 PRIVATE Oxide3216Assets)
if(WIN32)
    target_link_libraries(Oxide3216 PRIVATE iphlpapi ws2_32)   # the Wi-Fi remote's network list
endif()
