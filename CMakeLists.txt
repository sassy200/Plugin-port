cmake_minimum_required(VERSION 3.22)
project(OpenVSTHost VERSION 1.0.0 LANGUAGES C CXX OBJC OBJCXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Minimal AppKitStub dynamic framework for pre-patched native iOS VST3s
add_library(AppKitStub SHARED
    Source/AppKitStub/AppKitStub.c
    Source/AppKitStub/AppKitStub.h
)

set_target_properties(AppKitStub PROPERTIES
    FRAMEWORK TRUE
    MACOSX_FRAMEWORK_IDENTIFIER com.openaudio.appkitstub
    OUTPUT_NAME AppKitStub
    XCODE_ATTRIBUTE_LD_DYLIB_INSTALL_NAME "@rpath/AppKitStub.framework/AppKitStub"
    XCODE_ATTRIBUTE_IPHONEOS_DEPLOYMENT_TARGET "15.0"
    XCODE_ATTRIBUTE_SKIP_INSTALL "YES"
    XCODE_ATTRIBUTE_CODE_SIGN_IDENTITY ""
    XCODE_ATTRIBUTE_CODE_SIGNING_REQUIRED "NO"
    XCODE_ATTRIBUTE_CODE_SIGNING_ALLOWED "NO"
)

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
    UI_FILE_SHARING_ENABLED TRUE
    SUPPORTS_OPENING_FILES_IN_PLACE TRUE
    AU_SANDBOX_SAFE TRUE
)

target_sources(OpenVSTHost
    PRIVATE
        Source/PluginProcessor.cpp
        Source/PluginProcessor.h
        Source/PluginEditor.cpp
        Source/PluginEditor.h
        Source/AppKitShim.h
        Source/AppKitShim.mm
        Source/MachOUserLoader.cpp
        Source/MachOUserLoader.h
        Source/EmulatedVST3Host.cpp
        Source/EmulatedVST3Host.h
)

set_source_files_properties(Source/AppKitShim.mm PROPERTIES
    COMPILE_FLAGS "-fobjc-arc"
)

target_include_directories(OpenVSTHost
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/unicorn_ios/include"
)

target_compile_definitions(OpenVSTHost
    PUBLIC
        JUCE_WEB_BROWSER=0
        JUCE_USE_CURL=0
        JUCE_VST3_CAN_REPLACE_VST2=0
        JUCE_PLUGINHOST_VST3=0   # JUCE's own VST3 host is Mac/Win/Linux only; we use EmulatedVST3Host instead
        JUCE_PLUGINHOST_AU=0
        JUCE_DISPLAY_SPLASH_SCREEN=0
)

set(UNICORN_IOS_LIB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/unicorn_ios/lib")

target_link_libraries(OpenVSTHost
    PRIVATE
        AppKitStub
        "${UNICORN_IOS_LIB_DIR}/libunicorn.a"
        "${UNICORN_IOS_LIB_DIR}/libaarch64-softmmu.a"
        "${UNICORN_IOS_LIB_DIR}/libunicorn-common.a"
        juce::juce_audio_utils
        juce::juce_audio_processors
        juce::juce_gui_extra
        "-framework Metal"
        "-framework QuartzCore"
        "-framework CoreGraphics"
        "-framework UIKit"
        "-framework UniformTypeIdentifiers"
    PUBLIC
        juce::juce_recommended_config_flags
        juce::juce_recommended_lto_flags
        juce::juce_recommended_warning_flags
)

if(TARGET OpenVSTHost_Standalone)
    set_target_properties(OpenVSTHost_Standalone PROPERTIES
        XCODE_EMBED_FRAMEWORKS AppKitStub
        XCODE_EMBED_FRAMEWORKS_CODE_SIGN_ON_COPY OFF
        XCODE_ATTRIBUTE_LD_RUNPATH_SEARCH_PATHS "@executable_path/Frameworks"
    )
endif()

if(TARGET OpenVSTHost_AUv3)
    set_target_properties(OpenVSTHost_AUv3 PROPERTIES
        XCODE_EMBED_FRAMEWORKS AppKitStub
        XCODE_EMBED_FRAMEWORKS_CODE_SIGN_ON_COPY OFF
        XCODE_ATTRIBUTE_LD_RUNPATH_SEARCH_PATHS "@executable_path/Frameworks @executable_path/../../Frameworks"
    )
    MICROPHONE_PERMISSION_ENABLED TRUE
    MICROPHONE_PERMISSION_TEXT "Audio input is used to process sound through plug-ins."
