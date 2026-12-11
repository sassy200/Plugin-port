cmake_minimum_required(VERSION 3.22)
project(OpenVSTHost VERSION 1.0.0)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Uses the JUCE directory cloned and patched by GitHub Actions
add_subdirectory(JUCE)

juce_add_plugin(OpenVSTHost
    COMPANY_NAME "OpenAudio"
    BUNDLE_ID "com.openaudio.openvsthost"
    IS_SYNTH TRUE
    NEEDS_MIDI_INPUT TRUE
    NEEDS_MIDI_OUTPUT TRUE
    IS_MIDI_EFFECT FALSE
    EDITOR_WANTS_KEYBOARD_FOCUS TRUE
    COPY_PLUGIN_AFTER_BUILD FALSE
    PLUGIN_MANUFACTURER_CODE OpAu
    PLUGIN_CODE Ovst
    FORMATS AUv3 Standalone
    PRODUCT_NAME "OpenVSTHost"
    IPHONE_SCREEN_ORIENTATIONS UIInterfaceOrientationPortrait UIInterfaceOrientationLandscapeLeft UIInterfaceOrientationLandscapeRight
    IPAD_SCREEN_ORIENTATIONS UIInterfaceOrientationPortrait UIInterfaceOrientationPortraitUpsideDown UIInterfaceOrientationLandscapeLeft UIInterfaceOrientationLandscapeRight
    APP_GROUPS_ENABLED TRUE
    APP_GROUP_IDS "group.com.openaudio.openvsthost"
    UI_FILE_SHARING_ENABLED TRUE
    SUPPORTS_OPENING_FILES_IN_PLACE TRUE
)

target_sources(OpenVSTHost
    PRIVATE
        Source/PluginProcessor.cpp
        Source/PluginProcessor.h
        Source/PluginEditor.cpp
        Source/PluginEditor.h
)

target_compile_definitions(OpenVSTHost
    PUBLIC
        JUCE_WEB_BROWSER=0
        JUCE_USE_CURL=0
        JUCE_VST3_CAN_REPLACE_VST2=0
        JUCE_PLUGINHOST_VST3=1
        JUCE_PLUGINHOST_AU=0
        JUCE_DISPLAY_SPLASH_SCREEN=0
)

target_link_libraries(OpenVSTHost
    PRIVATE
        juce::juce_audio_utils
        juce::juce_audio_processors
        juce::juce_gui_extra
    PUBLIC
        juce::juce_recommended_config_flags
        juce::juce_recommended_lto_flags
        juce::juce_recommended_warning_flags
)
