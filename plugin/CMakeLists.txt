cmake_minimum_required(VERSION 3.22)
project(ToneMatch VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Folders with the source code of the three libraries (see README.md)
set(JUCE_DIR  "" CACHE PATH "JUCE 9.0.7")
set(NAM_DIR   "" CACHE PATH "NeuralAmpModelerCore 0.6.2")
set(EIGEN_DIR "" CACHE PATH "Eigen, commit bc3b39870ecb690a623a3f49149a358b95c5781d")
foreach(dir JUCE_DIR NAM_DIR EIGEN_DIR)
    if(NOT EXISTS "${${dir}}")
        message(FATAL_ERROR "Set -D${dir}=<folder>")
    endif()
endforeach()

if(MSVC)
    # Every target must use the same setting: Eigen's memory layout depends on it.
    add_compile_options(/arch:AVX2 /bigobj)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

add_subdirectory("${JUCE_DIR}" juce EXCLUDE_FROM_ALL)

add_library(common INTERFACE)
target_include_directories(common SYSTEM INTERFACE "${NAM_DIR}" "${NAM_DIR}/NAM" "${NAM_DIR}/Dependencies/nlohmann" "${EIGEN_DIR}")
target_compile_definitions(common INTERFACE NOMINMAX WIN32_LEAN_AND_MEAN NAM_SAMPLE_FLOAT NAM_ENABLE_A2_FAST)

# An object library, linked straight into each binary: NAM registers its model types in static
# initialisers, which a normal static library would drop.
file(GLOB NAM_SOURCES CONFIGURE_DEPENDS "${NAM_DIR}/NAM/*.cpp" "${NAM_DIR}/NAM/*/*.cpp")
add_library(nam OBJECT ${NAM_SOURCES})
target_link_libraries(nam PUBLIC common)

# --- helper used by scan_library.py
add_executable(nam_render Source/NamRender.cpp)
target_link_libraries(nam_render PRIVATE nam)

# --- the plugin
juce_add_plugin(ToneMatch
    PRODUCT_NAME "Tone Match"
    COMPANY_NAME "Tone Match"
    BUNDLE_ID com.tonematch.plugin
    PLUGIN_MANUFACTURER_CODE Tnmt
    PLUGIN_CODE Tnm1
    FORMATS VST3
    VST3_CATEGORIES Fx Distortion
    COPY_PLUGIN_AFTER_BUILD FALSE
    NEEDS_WEB_BROWSER FALSE
    NEEDS_CURL FALSE)

set(PLUGIN_SOURCES Source/Analysis.cpp Source/PluginProcessor.cpp Source/PluginEditor.cpp)
set(PLUGIN_DEFS JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0)

target_sources(ToneMatch PRIVATE ${PLUGIN_SOURCES})
target_compile_definitions(ToneMatch PUBLIC ${PLUGIN_DEFS})
target_link_libraries(ToneMatch
    PRIVATE juce::juce_audio_utils juce::juce_dsp common
    PUBLIC juce::juce_recommended_config_flags)
target_link_libraries(ToneMatch_VST3 PRIVATE nam)

# --- command-line checks (matching, audio, picture of the window)
juce_add_console_app(tone_match_tests PRODUCT_NAME "tone_match_tests")
target_sources(tone_match_tests PRIVATE Source/Tests.cpp ${PLUGIN_SOURCES})
target_compile_definitions(tone_match_tests PRIVATE ${PLUGIN_DEFS} JUCE_MODAL_LOOPS_PERMITTED=1)
target_link_libraries(tone_match_tests PRIVATE nam juce::juce_audio_utils juce::juce_dsp juce::juce_recommended_config_flags)
