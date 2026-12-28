cmake_minimum_required(VERSION 3.22)
project(AlSaadi VERSION 1.0.0)
set(CMAKE_CXX_STANDARD 17)
if(MSVC)
  add_compile_options(/utf-8)
endif()
include(FetchContent)
FetchContent_Declare(JUCE GIT_REPOSITORY https://github.com/juce-framework/JUCE.git GIT_TAG 8.0.8 GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(JUCE)
juce_add_plugin(AlSaadi
  PRODUCT_NAME "AlSaadi Rhythms" COMPANY_NAME "AlSaadi"
  PLUGIN_MANUFACTURER_CODE Alsd PLUGIN_CODE Rhy1
  FORMATS VST3 IS_SYNTH TRUE NEEDS_MIDI_INPUT TRUE
  VST3_CATEGORIES Instrument Sampler)
target_sources(AlSaadi PRIVATE Source/Plugin.cpp)
target_compile_definitions(AlSaadi PUBLIC JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0)
target_link_libraries(AlSaadi PRIVATE juce::juce_audio_utils PUBLIC juce::juce_recommended_config_flags)
