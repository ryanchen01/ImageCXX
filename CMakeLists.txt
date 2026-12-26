cmake_minimum_required(VERSION 3.24)
set(IMAGECXX_VERSION "0.1.0" CACHE STRING "Application and installer version")
if(NOT IMAGECXX_VERSION MATCHES "^(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)\\.(0|[1-9][0-9]*)$")
    message(FATAL_ERROR "IMAGECXX_VERSION must be major.minor.patch")
endif()
project(ImageCXX VERSION ${IMAGECXX_VERSION} LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
include(GNUInstallDirs)
include(CTest)
option(IMAGECXX_BUILD_BENCHMARKS "Build image-model and analysis benchmarks" OFF)
option(IMAGECXX_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(IMAGECXX_ENABLE_UPDATES "Enable automatic and manual update checks" OFF)

find_package(Qt6 6.12.0 EXACT REQUIRED COMPONENTS Core Network Gui GuiPrivate Widgets PrintSupport ShaderTools Svg QuickWidgets Graphs LinguistTools)
find_package(ITK 5.4 REQUIRED COMPONENTS ITKCommon ITKIOImageBase ITKIOMeta ITKIONIFTI ITKIONRRD
    ITKSmoothing ITKImageIntensity ITKMathematicalMorphology ITKImageGrid)
list(FILTER ITK_INCLUDE_DIRS EXCLUDE REGEX "^/Library/Developer/CommandLineTools/SDKs/.*")
# ITK I/O adapters select their readers explicitly; keep ITK include paths target-local.
find_package(TIFF REQUIRED)
find_package(DCMTK CONFIG REQUIRED)
qt_standard_project_setup(REQUIRES 6.12)

add_library(imagecxx_core STATIC core/image.cpp core/roi.cpp core/history.cpp core/memory.cpp)
target_include_directories(imagecxx_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(imagecxx_core PUBLIC Qt6::Core Qt6::Gui)

add_library(imagecxx_processing STATIC processing/calculator.cpp processing/analysis.cpp processing/pixel_edit.cpp processing/processing.cpp processing/reslice.cpp processing/projection.cpp)
target_link_libraries(imagecxx_processing PUBLIC imagecxx_core PRIVATE ${ITK_LIBRARIES})
target_include_directories(imagecxx_processing SYSTEM PRIVATE ${ITK_INCLUDE_DIRS})
target_link_directories(imagecxx_processing INTERFACE ${ITK_LIBRARY_DIRS})
if(MSVC)
    # ITK filters instantiated for each pixel type and dimension exceed the default section limit.
    target_compile_options(imagecxx_processing PRIVATE /bigobj)
endif()

add_library(imagecxx_io STATIC io/image_io.cpp io/image_import.cpp io/itk_io.cpp io/dicom_io.cpp)
target_link_libraries(imagecxx_io PUBLIC imagecxx_core PRIVATE TIFF::TIFF ${ITK_LIBRARIES} ITKniftiio DCMTK::dcmdata DCMTK::dcmjpeg DCMTK::dcmjpls)
target_include_directories(imagecxx_io SYSTEM PRIVATE ${ITK_INCLUDE_DIRS} ${DCMTK_INCLUDE_DIRS})
target_link_directories(imagecxx_io INTERFACE ${ITK_LIBRARY_DIRS})

add_library(imagecxx_app STATIC app/command_registry.cpp app/processing_commands.cpp app/job_scheduler.cpp
    app/batch.cpp app/update_release.cpp)
target_link_libraries(imagecxx_app PUBLIC imagecxx_core imagecxx_processing imagecxx_io)
if(APPLE)
    enable_language(OBJCXX)
    target_sources(imagecxx_app PRIVATE app/platform_activation_mac.mm)
    set_source_files_properties(app/platform_activation_mac.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(imagecxx_app PRIVATE "-framework AppKit")
endif()

add_library(imagecxx_viewer STATIC viewer/image_viewer.cpp viewer/slice_canvas.cpp)
target_link_libraries(imagecxx_viewer PUBLIC imagecxx_core Qt6::Widgets PRIVATE Qt6::GuiPrivate)
qt_add_shaders(imagecxx_viewer imagecxx_viewer_shaders PREFIX "/imagecxx"
    BASE "viewer/shaders" FILES viewer/shaders/slice.vert viewer/shaders/slice.frag)

add_library(imagecxx_plots STATIC plots/plot_widget.cpp plots/gel_window.cpp)
target_link_libraries(imagecxx_plots PUBLIC Qt6::Widgets PRIVATE Qt6::QuickWidgets Qt6::Graphs imagecxx_processing)
set_source_files_properties(plots/Plot.qml PROPERTIES QT_RESOURCE_ALIAS Plot.qml)
qt_add_qml_module(imagecxx_plots URI ImageCXX.Plots VERSION 1.0 NO_PLUGIN
    RESOURCE_PREFIX "/qt/qml" OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/qml/ImageCXX/Plots" QML_FILES plots/Plot.qml)

add_library(imagecxx_ui STATIC mainwindow.cpp ui/mainwindow_panels.cpp ui/mainwindow_analysis.cpp
    ui/dialogs.cpp ui/clipboard.cpp ui/image_window.cpp ui/document_widget.cpp ui/overlay_window.cpp)
target_link_libraries(imagecxx_ui PUBLIC imagecxx_app imagecxx_viewer imagecxx_plots Qt6::Widgets Qt6::Svg Qt6::PrintSupport PRIVATE Qt6::GuiPrivate)
qt_add_resources(imagecxx_ui imagecxx_icons PREFIX "/" BASE "resources" FILES
    resources/icons/open.svg resources/icons/pointer.svg resources/icons/rectangle.svg resources/icons/ellipse.svg
    resources/icons/polygon.svg resources/icons/line.svg resources/icons/measure.svg
    resources/icons/histogram.svg resources/icons/undo.svg resources/icons/imagecxx.svg)
qt_add_executable(ImageCXX WIN32 MACOSX_BUNDLE main.cpp app/file_open_service.cpp)
target_link_libraries(ImageCXX PRIVATE imagecxx_ui Qt6::Network)
set(IMAGECXX_TRANSLATION_LANGUAGES "en_US" CACHE STRING "Semicolon-separated translation locales")
set(imagecxx_ts_files)
foreach(language IN LISTS IMAGECXX_TRANSLATION_LANGUAGES)
    list(APPEND imagecxx_ts_files "${CMAKE_CURRENT_SOURCE_DIR}/ImageCXX_${language}.ts")
endforeach()
qt_add_translations(TARGETS ImageCXX
    SOURCE_TARGETS imagecxx_core imagecxx_processing imagecxx_io imagecxx_app imagecxx_viewer imagecxx_plots imagecxx_ui ImageCXX
    SOURCES app/update_checker.cpp app/update_checker_mac.mm
    TS_FILES ${imagecxx_ts_files}
    RESOURCE_PREFIX "/i18n"
    LUPDATE_TARGET ImageCXX_lupdate
    LRELEASE_TARGET ImageCXX_lrelease
    LUPDATE_OPTIONS -source-language en_US
    LRELEASE_OPTIONS -nounfinished)

if(WIN32)
    enable_language(RC)
    configure_file(packaging/windows/ImageCXX.rc.in "${CMAKE_CURRENT_BINARY_DIR}/ImageCXX.rc" @ONLY)
    target_sources(ImageCXX PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/ImageCXX.rc")
elseif(APPLE)
    target_sources(ImageCXX PRIVATE resources/icons/imagecxx.icns)
    set_source_files_properties(resources/icons/imagecxx.icns PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
    set_target_properties(ImageCXX PROPERTIES MACOSX_BUNDLE_ICON_FILE imagecxx.icns
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/packaging/macos/Info.plist.in")
endif()
target_compile_definitions(ImageCXX PRIVATE IMAGECXX_VERSION="${PROJECT_VERSION}")
if(IMAGECXX_ENABLE_UPDATES)
    find_package(Qt6 REQUIRED COMPONENTS Network)
    target_sources(ImageCXX PRIVATE app/update_checker.cpp)
    target_link_libraries(ImageCXX PRIVATE Qt6::Network)
    target_compile_definitions(ImageCXX PRIVATE IMAGECXX_ENABLE_UPDATES)
    if(APPLE)
        enable_language(OBJCXX)
        set(IMAGECXX_SPARKLE_ROOT "" CACHE PATH "Extracted Sparkle distribution")
        find_library(SPARKLE_FRAMEWORK Sparkle PATHS "${IMAGECXX_SPARKLE_ROOT}" NO_DEFAULT_PATH REQUIRED)
        target_sources(ImageCXX PRIVATE app/update_checker_mac.mm)
        set_source_files_properties(app/update_checker_mac.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
        target_link_libraries(ImageCXX PRIVATE "${SPARKLE_FRAMEWORK}" "-framework AppKit")
        set_target_properties(ImageCXX PROPERTIES
            MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/packaging/macos/Info.plist.in"
            BUILD_RPATH "@executable_path/../Frameworks")
        add_custom_command(TARGET ImageCXX POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E rm -rf "$<TARGET_BUNDLE_DIR:ImageCXX>/Contents/Frameworks/Sparkle.framework"
            COMMAND /usr/bin/ditto "${SPARKLE_FRAMEWORK}" "$<TARGET_BUNDLE_DIR:ImageCXX>/Contents/Frameworks/Sparkle.framework")
    endif()
endif()
set_target_properties(ImageCXX PROPERTIES MACOSX_BUNDLE_GUI_IDENTIFIER com.ryanchen01.ImageCXX
    MACOSX_BUNDLE_BUNDLE_VERSION ${PROJECT_VERSION} MACOSX_BUNDLE_SHORT_VERSION_STRING ${PROJECT_VERSION})

foreach(target imagecxx_core imagecxx_io imagecxx_processing imagecxx_app imagecxx_viewer imagecxx_plots imagecxx_ui ImageCXX)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive-)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
        if(IMAGECXX_SANITIZERS)
            target_compile_options(${target} PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
            target_link_options(${target} PUBLIC -fsanitize=address,undefined)
        endif()
    endif()
endforeach()

if(BUILD_TESTING)
    find_package(GTest CONFIG REQUIRED)
    add_executable(imagecxx_tests tests/core_tests.cpp tests/calculator_tests.cpp tests/processing_tests.cpp tests/gel_tests.cpp tests/io_tests.cpp tests/app_tests.cpp tests/update_tests.cpp)
    target_link_libraries(imagecxx_tests PRIVATE imagecxx_app TIFF::TIFF DCMTK::dcmdata GTest::gtest_main)
    add_executable(imagecxx_file_open_tests tests/file_open_tests.cpp app/file_open_service.cpp)
    target_include_directories(imagecxx_file_open_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(imagecxx_file_open_tests PRIVATE Qt6::Widgets Qt6::Network GTest::gtest)
    if(APPLE)
        target_sources(imagecxx_file_open_tests PRIVATE app/platform_activation_mac.mm)
        target_link_libraries(imagecxx_file_open_tests PRIVATE "-framework AppKit")
    endif()
    add_test(NAME file_open_integration COMMAND imagecxx_file_open_tests)
    set_tests_properties(file_open_integration PROPERTIES TIMEOUT 30 ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
    include(GoogleTest)
    gtest_discover_tests(imagecxx_tests DISCOVERY_MODE PRE_TEST)
    add_executable(imagecxx_ui_tests tests/ui_tests.cpp tests/ui_shortcuts_clipboard_tests.cpp
        tests/ui_analysis_tests.cpp tests/ui_io_dialogs_tests.cpp
        tests/viewer_tests.cpp tests/overlay_tests.cpp tests/scheduler_tests.cpp tests/plot_tests.cpp)
    target_link_libraries(imagecxx_ui_tests PRIVATE imagecxx_ui DCMTK::dcmdata GTest::gtest Qt6::QuickWidgets Qt6::Graphs)
    add_test(NAME ui_integration COMMAND imagecxx_ui_tests)
    # Start the longest test first on fresh CI runners without CTest timing history.
    set_tests_properties(ui_integration PROPERTIES COST 100 TIMEOUT 60 ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()
if(IMAGECXX_BUILD_BENCHMARKS)
    find_package(benchmark CONFIG REQUIRED)
    add_executable(imagecxx_benchmarks benchmarks/image_benchmarks.cpp)
    target_link_libraries(imagecxx_benchmarks PRIVATE imagecxx_processing imagecxx_viewer benchmark::benchmark_main)
endif()

install(TARGETS ImageCXX BUNDLE DESTINATION . RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
qt_generate_deploy_qml_app_script(TARGET ImageCXX OUTPUT_SCRIPT deploy_script NO_UNSUPPORTED_PLATFORM_ERROR)
install(SCRIPT ${deploy_script})
if(UNIX AND NOT APPLE)
    install(FILES packaging/linux/com.ryanchen01.ImageCXX.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
    install(FILES packaging/linux/com.ryanchen01.ImageCXX.xml DESTINATION ${CMAKE_INSTALL_DATADIR}/mime/packages)
    install(FILES resources/icons/imagecxx.svg DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps
        RENAME com.ryanchen01.ImageCXX.svg)
endif()
