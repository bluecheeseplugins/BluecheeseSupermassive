cmake_minimum_required(VERSION 3.22)

project(BluecheeseSupermassive VERSION 1.0.0 LANGUAGES C CXX)

option(BLUECHEESE_BUILD_PLUGIN "Build the VST3 plugin (requires JUCE)" ON)
option(BLUECHEESE_BUILD_TESTS "Build the host-free DSP unit tests" ON)
set(BLUECHEESE_JUCE_DIR "" CACHE PATH
    "Path to a local JUCE checkout. Leave empty to fetch JUCE 8.0.4 via FetchContent.")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# ============================================================================
#  DSP unit tests (pure C++, no JUCE dependency — fast and CI-friendly)
# ============================================================================
if(BLUECHEESE_BUILD_TESTS)
    enable_testing()
    add_executable(BluecheeseSupermassiveDspTests tests/DspTests.cpp)
    target_include_directories(BluecheeseSupermassiveDspTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
    target_compile_features(BluecheeseSupermassiveDspTests PRIVATE cxx_std_20)
    add_test(NAME BluecheeseSupermassiveDspTests COMMAND BluecheeseSupermassiveDspTests)
endif()

# ============================================================================
#  VST3 plugin
# ============================================================================
if(NOT BLUECHEESE_BUILD_PLUGIN)
    return()
endif()

if(BLUECHEESE_JUCE_DIR AND EXISTS "${BLUECHEESE_JUCE_DIR}/CMakeLists.txt")
    # Explicit binary dir: required when the JUCE checkout lives outside
    # this project tree (the usual case for --juce-dir).
    add_subdirectory("${BLUECHEESE_JUCE_DIR}" "${CMAKE_BINARY_DIR}/JUCE")
else()
    include(FetchContent)
    FetchContent_Declare(
        juce
        GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
        GIT_TAG        8.0.4
        GIT_SHALLOW    TRUE
    )
    FetchContent_MakeAvailable(juce)
endif()

juce_add_plugin(BluecheeseSupermassive
    COMPANY_NAME              "Bluecheese"
    BUNDLE_ID                 "com.bluecheese.supermassive"
    PLUGIN_MANUFACTURER_CODE  Blch
    PLUGIN_CODE               BlSm
    PLUGIN_NAME               "Bluecheese Supermassive"
    PRODUCT_NAME              "Bluecheese Supermassive"
    FORMATS                   VST3
    NEEDS_WEB_BROWSER           TRUE
    NEEDS_WEBVIEW2              TRUE
    IS_SYNTH                  FALSE
    IS_MIDI_EFFECT            FALSE
    NEEDS_MIDI_INPUT          FALSE
    NEEDS_MIDI_OUTPUT         FALSE
    EDITOR_WANTS_KEYBOARD_FOCUS TRUE
    VST3_CATEGORIES           "Fx" "Reverb"
    VERSION                   "${PROJECT_VERSION}"
)

juce_add_binary_data(BluecheeseAssets
    HEADER_NAME BluecheeseAssets.h
    NAMESPACE   BluecheeseAssets
    SOURCES     Assets/logo.png
                Assets/index.html
)

juce_generate_juce_header(BluecheeseSupermassive)

target_sources(BluecheeseSupermassive PRIVATE
    Source/PluginProcessor.cpp
    Source/PluginProcessor.h
    Source/PluginEditor.cpp
    Source/PluginEditor.h
    Source/Parameters.cpp
    Source/Parameters.h
    Source/Dsp/OnePole.h
    Source/Dsp/ParameterRanges.h
    Source/Dsp/ReverbEngine.h
    Source/Dsp/Safety.h
    Source/Dsp/Smoother.h
)

target_compile_definitions(BluecheeseSupermassive PUBLIC
    JUCE_WEB_BROWSER=1
    JUCE_USE_WIN_WEBVIEW2_WITH_STATIC_LINKING=1
    JUCE_USE_CURL=0
    JUCE_VST3_CAN_REPLACE_VST2=0
)

target_compile_features(BluecheeseSupermassive PRIVATE cxx_std_20)

target_link_libraries(BluecheeseSupermassive PRIVATE
    BluecheeseAssets
    juce::juce_audio_utils
    juce::juce_gui_extra
    juce::juce_dsp
    juce::juce_recommended_warning_flags
)
