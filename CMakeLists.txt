cmake_minimum_required(VERSION 3.16)
project(rf_monitor_gui CXX)

# Independent, runtime-disabled DJI broadcast decoder. No additional SDR owner.
option(RFMON_ENABLE_DJI_DRONEID "Build the optional Drones tab with DJI and Wi-Fi Remote ID decoders" ON)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# This machine has a Homebrew/linuxbrew `ld` earlier on PATH than the
# system linker. The Homebrew ld's built-in library search path does not
# include Ubuntu's multiarch dir (/usr/lib/x86_64-linux-gnu), so it fails
# to locate transitive shared-library dependencies (libX11, libGLdispatch,
# etc.) even though they are installed. -B/usr/bin tells gcc/g++ to look in
# /usr/bin first for its subprograms (ld, as, ...), forcing use of the
# system linker, which has the correct multiarch search path built in.
add_link_options(-B/usr/bin)

# ---------------------------------------------------------------------------
# Dependencies
# ---------------------------------------------------------------------------
find_package(PkgConfig REQUIRED)
# This system only ships the glfw3 pkg-config file, not a CMake config
# package, so pull it in via pkg-config and link the imported target it
# generates (PkgConfig::GLFW) rather than assuming Glfw3::glfw3 exists.
pkg_check_modules(GLFW REQUIRED IMPORTED_TARGET glfw3)

# KissFFT (libkissfft-dev) - single-precision build, matches our
# complex64 IQ data. Only ships a pkg-config file, not a CMake package.
pkg_check_modules(KISSFFT REQUIRED IMPORTED_TARGET kissfft-float)

find_package(OpenGL REQUIRED)
find_package(Threads REQUIRED)

# UHD (libuhd-dev) - ships an old-style CMake config package (UHD_LIBRARIES/
# UHD_INCLUDE_DIRS variables, no modern imported target).
find_package(UHD REQUIRED)

# ---------------------------------------------------------------------------
# Dear ImGui (vendored under third_party/imgui, pinned to v1.92.9)
# ---------------------------------------------------------------------------
set(IMGUI_DIR ${CMAKE_SOURCE_DIR}/third_party/imgui)

set(IMGUI_SOURCES
  ${IMGUI_DIR}/imgui.cpp
  ${IMGUI_DIR}/imgui_draw.cpp
  ${IMGUI_DIR}/imgui_tables.cpp
  ${IMGUI_DIR}/imgui_widgets.cpp
  ${IMGUI_DIR}/imgui_demo.cpp
  ${IMGUI_DIR}/backends/imgui_impl_glfw.cpp
  ${IMGUI_DIR}/backends/imgui_impl_opengl3.cpp
)

# ---------------------------------------------------------------------------
# Application sources
#
# main.cpp is always built. Any additional RF/DSP/.cpp files dropped into
# src/ (e.g. config.cpp, spectrum.cpp, detector.cpp, classifier.cpp,
# registry.cpp, sdr_capture.cpp, scanner.cpp) are picked up automatically by
# the glob below -- no CMakeLists.txt edit needed to add a new source file.
# If you add/remove files and CMake doesn't notice, just re-run the cmake
# configure step (glob is evaluated at configure time).
# ---------------------------------------------------------------------------
file(GLOB APP_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/*.cpp)

add_executable(rf_monitor_gui
  ${APP_SOURCES}
  src/gui/app_shell.cpp
  src/gui/protocol_icon.cpp
  src/gui/rf_workspace.cpp
  ${IMGUI_SOURCES}
)

target_include_directories(rf_monitor_gui PRIVATE
  ${CMAKE_SOURCE_DIR}/src
  ${IMGUI_DIR}
  ${IMGUI_DIR}/backends
  ${GLFW_INCLUDE_DIRS}
  ${UHD_INCLUDE_DIRS}
)

# Lets src/lora_master.cpp resolve its persistent-storage directory
# from the source tree root rather than the process's current working
# directory (which has always just been wherever the binary happened
# to be launched from, e.g. build/) - so a build/ wipe/rebuild can
# never take the "permanent" master emitter list down with it.
target_compile_definitions(rf_monitor_gui PRIVATE PROJECT_ROOT_DIR="${CMAKE_SOURCE_DIR}")

target_link_libraries(rf_monitor_gui PRIVATE
  PkgConfig::GLFW
  PkgConfig::KISSFFT
  OpenGL::GL
  Threads::Threads
  dl
  ${UHD_LIBRARIES}
)

# ---------------------------------------------------------------------------
# Synthetic DSP correctness test - pure software, no SDR/GUI dependency.
# Direct C++ port of the validated Python prototype's tests/test_dsp.py.
# ---------------------------------------------------------------------------
add_executable(test_dsp
  tests/test_dsp.cpp
  src/spectrum.cpp
  src/detector.cpp
  src/classifier.cpp
)
target_include_directories(test_dsp PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_dsp PRIVATE PkgConfig::KISSFFT)

# ---------------------------------------------------------------------------
# Bluetooth LE advertising and IEEE 802.15.4 / Zigbee decoders (receive-only,
# fed by the existing 2.4 GHz captures). wifi_vendor.cpp comes from the
# GUI's own source glob; the test adds it explicitly.
# ---------------------------------------------------------------------------
add_library(rfmon_shortrange STATIC
  src/shortrange/ble.cpp
  src/shortrange/ieee802154.cpp
  src/shortrange/assigned_numbers.cpp
  src/shortrange/monitor.cpp
)
target_include_directories(rfmon_shortrange PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(rfmon_shortrange PUBLIC Threads::Threads)
target_link_libraries(rf_monitor_gui PRIVATE rfmon_shortrange)
add_executable(test_shortrange_dsp tests/test_shortrange_dsp.cpp src/wifi_vendor.cpp)
target_link_libraries(test_shortrange_dsp PRIVATE rfmon_shortrange)
add_test(NAME shortrange_dsp COMMAND test_shortrange_dsp)
set_tests_properties(shortrange_dsp PROPERTIES TIMEOUT 120)
target_sources(rf_monitor_gui PRIVATE src/shortrange/panel.cpp)
add_executable(test_shortrange_panel tests/test_shortrange_panel.cpp src/shortrange/panel.cpp src/gui/app_shell.cpp src/wifi_vendor.cpp
  ${IMGUI_DIR}/imgui.cpp ${IMGUI_DIR}/imgui_draw.cpp ${IMGUI_DIR}/imgui_tables.cpp ${IMGUI_DIR}/imgui_widgets.cpp)
target_include_directories(test_shortrange_panel PRIVATE ${IMGUI_DIR})
target_link_libraries(test_shortrange_panel PRIVATE rfmon_shortrange)
add_test(NAME shortrange_panel COMMAND test_shortrange_panel)
set_tests_properties(shortrange_panel PROPERTIES TIMEOUT 120)

# ---------------------------------------------------------------------------
# Synthetic LoRa PHY codec correctness test - pure software, no hardware.
# Direct C++ port of the validated Python prototype's tests/test_lora_phy.py.
# ---------------------------------------------------------------------------
add_executable(test_lora_phy
  tests/test_lora_phy.cpp
  src/lora_phy.cpp
)
target_include_directories(test_lora_phy PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_lora_phy PRIVATE PkgConfig::KISSFFT)

# ---------------------------------------------------------------------------
# Synthetic correctness test for the second, standards-compliant
# (SX1272/76-family) LoRa PHY codec - see src/lora_phy_std.hpp for what
# this is and why it exists alongside lora_phy.cpp's self-consistent
# one. Pure software, no hardware.
# ---------------------------------------------------------------------------
add_executable(test_lora_phy_std
  tests/test_lora_phy_std.cpp
  src/lora_phy_std.cpp
)
target_include_directories(test_lora_phy_std PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_lora_phy_std PRIVATE PkgConfig::KISSFFT)

# ---------------------------------------------------------------------------
# Synthetic correctness test for the Wi-Fi DSSS/OFDM modulation
# correlators - see src/wifi_phy.hpp. Pure software, no hardware.
# ---------------------------------------------------------------------------
add_executable(test_wifi_phy
  tests/test_wifi_phy.cpp
  src/wifi_phy.cpp
)
target_include_directories(test_wifi_phy PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_wifi_phy PRIVATE PkgConfig::KISSFFT)

# ---------------------------------------------------------------------------
# 802.11 frame-layer decode (PLCP header, FCS, descrambler, beacon
# MAC/IE parsing) - see src/wifi_frame.hpp. Pure byte logic, no DSP and
# no hardware; every checksum is asserted against a PUBLISHED vector
# rather than against anything this codebase generates.
# ---------------------------------------------------------------------------
add_executable(test_wifi_frame
  tests/test_wifi_frame.cpp
  src/wifi_frame.cpp
)
target_include_directories(test_wifi_frame PRIVATE ${CMAKE_SOURCE_DIR}/src)

# ---------------------------------------------------------------------------
# End-to-end 802.11b 1 Mbps DSSS receive chain - see src/wifi_dsss_rx.hpp.
# The test's transmitter is written independently of the receiver so a
# pass means it decodes 802.11, not that two copies of the same mistake
# agree. Pure software, no hardware.
# ---------------------------------------------------------------------------
add_executable(test_wifi_dsss_rx
  tests/test_wifi_dsss_rx.cpp
  src/wifi_dsss_rx.cpp
  src/wifi_rf_features.cpp
  src/wifi_frame.cpp
)
target_include_directories(test_wifi_dsss_rx PRIVATE ${CMAKE_SOURCE_DIR}/src)

# ---------------------------------------------------------------------------
# Adversarial stress matrix for the 2.4GHz classifier - detection rate
# and misclassification rate vs SNR, plus a false-positive battery
# against carriers/noise. Uses spec-faithful signal generators that do
# NOT share formulas with the code under test (see the file header for
# why the original suite was circular). Pure software, no hardware.
# ---------------------------------------------------------------------------
add_executable(test_wifi_stress
  tests/test_wifi_stress.cpp
  src/wifi_phy.cpp
)
target_include_directories(test_wifi_stress PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_wifi_stress PRIVATE PkgConfig::KISSFFT)

# ---------------------------------------------------------------------------
# Synthetic correctness test for RF fingerprint extraction - see
# src/fingerprint.hpp. Pure software, no hardware.
# ---------------------------------------------------------------------------
add_executable(test_fingerprint
  tests/test_fingerprint.cpp
  src/fingerprint.cpp
)
target_include_directories(test_fingerprint PRIVATE ${CMAKE_SOURCE_DIR}/src)

# ---------------------------------------------------------------------------
# Synthetic correctness test for Wi-Fi RF fingerprint extraction - see
# src/wifi_fingerprint.hpp. A separate engine from the LoRa one above
# (different PHY, different preamble structure) - see that file's own
# header for why. Pure software, no hardware.
# ---------------------------------------------------------------------------
add_executable(test_wifi_fingerprint
  tests/test_wifi_fingerprint.cpp
  src/wifi_fingerprint.cpp
  src/wifi_phy.cpp
  src/wifi_dsss_rx.cpp
  src/wifi_rf_features.cpp
  src/wifi_frame.cpp
)
target_include_directories(test_wifi_fingerprint PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_wifi_fingerprint PRIVATE PkgConfig::KISSFFT)

# ---------------------------------------------------------------------------
# Correctness test for WifiMasterList - persistence and MAC-vs-
# fingerprint-cluster matching. Pure software, no hardware. Points at
# temp directories rather than PROJECT_ROOT_DIR (mirrors
# test_lora_master's own reasoning), so no compile definition needed.
# ---------------------------------------------------------------------------
add_executable(test_wifi_master
  tests/test_wifi_master.cpp
  src/wifi_master.cpp
)
target_include_directories(test_wifi_master PRIVATE ${CMAKE_SOURCE_DIR}/src)

# ---------------------------------------------------------------------------
# Correctness test for DeviceRegistry - permanence and RF-fingerprint
# matching. Pure software, no hardware.
# ---------------------------------------------------------------------------
add_executable(test_registry
  tests/test_registry.cpp
  src/registry.cpp
)
target_include_directories(test_registry PRIVATE ${CMAKE_SOURCE_DIR}/src)

# ---------------------------------------------------------------------------
# Correctness test for the persistent cross-run LoRa master emitter
# list - see src/lora_master.hpp. Pure software, no hardware; points at
# temp directories rather than PROJECT_ROOT_DIR, so no compile
# definition needed here (see lora_master_.cpp's constructor - it takes
# the directory as a plain argument).
# ---------------------------------------------------------------------------
add_executable(test_lora_master
  tests/test_lora_master.cpp
  src/lora_master.cpp
  src/fingerprint.cpp
)
target_include_directories(test_lora_master PRIVATE ${CMAKE_SOURCE_DIR}/src)

# ---------------------------------------------------------------------------
# Validation spike (see tools/sf_estimator_spike.cpp) for a proposed
# non-brute-force SF/BW estimator - NOT wired into the production
# scanner. Needs the real X310 + a live TarangMini burst to be useful.
# ---------------------------------------------------------------------------
add_executable(sf_estimator_spike
  tools/sf_estimator_spike.cpp
  src/sdr_capture.cpp
  src/spectrum.cpp
  src/detector.cpp
  src/classifier.cpp
  src/wifi_phy.cpp
  src/lora_phy.cpp
  src/lora_phy_std.cpp
)
target_include_directories(sf_estimator_spike PRIVATE ${CMAKE_SOURCE_DIR}/src ${UHD_INCLUDE_DIRS})
target_link_libraries(sf_estimator_spike PRIVATE PkgConfig::KISSFFT Threads::Threads dl ${UHD_LIBRARIES})

# ---------------------------------------------------------------------------
# Manual hardware validation tool (see tools/band_smoke_test.cpp) - not
# part of the GUI, needs the real B210 and a couple minutes to run.
# ---------------------------------------------------------------------------
add_executable(band_smoke_test
  tools/band_smoke_test.cpp
  src/config.hpp
  src/scanner.cpp
  src/sdr_capture.cpp
  src/registry.cpp
  src/spectrum.cpp
  src/detector.cpp
  src/classifier.cpp
  src/lora_phy.cpp
  src/lora_phy_std.cpp
  src/wifi_phy.cpp
  src/wifi_frame.cpp
  src/wifi_dsss_rx.cpp
  src/wifi_rf_features.cpp
  src/wifi_fingerprint.cpp
  src/wifi_master.cpp
  src/fingerprint.cpp
  src/lora_master.cpp
)
target_include_directories(band_smoke_test PRIVATE ${CMAKE_SOURCE_DIR}/src ${UHD_INCLUDE_DIRS})
target_link_libraries(band_smoke_test PRIVATE PkgConfig::KISSFFT Threads::Threads dl ${UHD_LIBRARIES})
# See rf_monitor_gui's own compile definition above for why.
target_compile_definitions(band_smoke_test PRIVATE PROJECT_ROOT_DIR="${CMAKE_SOURCE_DIR}")

# Wi-Fi identity persistence uses a real JSON parser for arbitrary SSID/WPS strings.
find_path(WIFI_JSON_INCLUDE_DIR nlohmann/json.hpp)
if(NOT WIFI_JSON_INCLUDE_DIR)
  message(FATAL_ERROR "Wi-Fi identity storage requires nlohmann JSON >= 3.9 (nlohmann-json3-dev)")
endif()
foreach(target rf_monitor_gui band_smoke_test test_wifi_master)
  target_include_directories(${target} PRIVATE ${WIFI_JSON_INCLUDE_DIR})
endforeach()
# Application sources already include wifi_vendor.cpp via APP_SOURCES.
foreach(target band_smoke_test test_wifi_master)
  target_sources(${target} PRIVATE src/wifi_vendor.cpp)
endforeach()
target_sources(test_wifi_master PRIVATE src/wifi_frame.cpp)

add_executable(test_wifi_identity tests/test_wifi_identity.cpp src/wifi_frame.cpp
               src/wifi_master.cpp src/wifi_vendor.cpp)
target_include_directories(test_wifi_identity PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR})

# Optional offscreen validation of the actual Wi-Fi GUI (no radio or display server).
find_path(WIFI_EGL_INCLUDE_DIR EGL/egl.h)
find_library(WIFI_EGL_LIBRARY EGL)
if(WIFI_EGL_INCLUDE_DIR AND WIFI_EGL_LIBRARY)
  add_executable(test_wifi_gui src/gui/app_shell.cpp tests/test_wifi_gui.cpp src/wifi_gui.cpp src/wifi_frame.cpp src/security_gui.cpp
      src/security/wifi_mac_frame.cpp src/security/wifi_frame_event.cpp src/security/wifi_security_io.cpp
      src/security/wifi_security_state.cpp src/security/wifi_security_monitor.cpp
      src/security/wifi_security_baseline.cpp src/security/wifi_security_incidents.cpp src/security/wifi_security_flood.cpp src/security/wifi_security_beacon_replay.cpp src/security/wifi_security_transactions.cpp src/security/wifi_security_rf_identity.cpp
      ${IMGUI_DIR}/imgui.cpp ${IMGUI_DIR}/imgui_draw.cpp ${IMGUI_DIR}/imgui_tables.cpp
      ${IMGUI_DIR}/imgui_widgets.cpp ${IMGUI_DIR}/backends/imgui_impl_opengl3.cpp)
  target_include_directories(test_wifi_gui PRIVATE ${CMAKE_SOURCE_DIR}/src ${IMGUI_DIR} ${WIFI_EGL_INCLUDE_DIR}
      ${WIFI_JSON_INCLUDE_DIR})
  target_compile_definitions(test_wifi_gui PRIVATE PROJECT_ROOT_DIR="${CMAKE_SOURCE_DIR}")
  target_link_libraries(test_wifi_gui PRIVATE OpenGL::GL ${WIFI_EGL_LIBRARY} Threads::Threads dl)
endif()

# ---------------------------------------------------------------------------
# wifi_test_bench - standalone Wi-Fi 2.4GHz RF-parameter test bench, kept
# entirely separate from rf_monitor_gui above (does not touch main.cpp,
# scanner.*, wifi_master.*, wifi_gui.*, or anything else that app owns).
# Lives under src/bench/ specifically so it's invisible to the
# APP_SOURCES glob a few hundred lines up - rf_monitor_gui's own file set
# is unaffected by anything added here. Links the SAME production RF
# files (wifi_phy.cpp/wifi_fingerprint.cpp/wifi_frame.cpp/
# wifi_dsss_rx.cpp/spectrum.cpp/sdr_capture.cpp) rather than copies, so
# its math is identical to the main app's - only the capture loop and
# UI around it are new.
#
# ImPlot (vendored under third_party/implot, current upstream - the
# copy in the sibling usrp-x310 project is too old for this repo's
# ImGui 1.92.9, see the git history for that investigation) is the one
# new dependency this target introduces; nothing else in the repo uses
# or needs it.
# ---------------------------------------------------------------------------
set(IMPLOT_DIR ${CMAKE_SOURCE_DIR}/third_party/implot)
set(IMPLOT_SOURCES
  ${IMPLOT_DIR}/implot.cpp
  ${IMPLOT_DIR}/implot_items.cpp
)

add_executable(wifi_test_bench
  src/bench/bench_main.cpp
  src/bench/bench_capture.cpp
  src/bench/bench_tx.cpp
  src/bench/bench_gui.cpp
  src/sdr_capture.cpp
  src/wifi_phy.cpp
  src/wifi_fingerprint.cpp
  src/wifi_frame.cpp
  src/wifi_dsss_rx.cpp
  src/wifi_rf_features.cpp
  src/spectrum.cpp
  ${IMGUI_SOURCES}
  ${IMPLOT_SOURCES}
)
target_include_directories(wifi_test_bench PRIVATE
  ${CMAKE_SOURCE_DIR}/src
  ${CMAKE_SOURCE_DIR}/src/bench
  ${IMGUI_DIR}
  ${IMGUI_DIR}/backends
  ${IMPLOT_DIR}
  ${GLFW_INCLUDE_DIRS}
  ${UHD_INCLUDE_DIRS}
)
target_link_libraries(wifi_test_bench PRIVATE
  PkgConfig::GLFW
  PkgConfig::KISSFFT
  OpenGL::GL
  Threads::Threads
  dl
  ${UHD_LIBRARIES}
)

# ---------------------------------------------------------------------------
# Software loopback test for the test bench's TX waveform generators -
# see tests/test_bench_tx.cpp's own header for why this is the one part
# of the bench that gets a dedicated correctness test. No radio, no
# GUI; links UHD only because bench_tx.cpp's BenchTx class references
# it (never actually called here).
# ---------------------------------------------------------------------------
add_executable(test_bench_tx
  tests/test_bench_tx.cpp
  src/bench/bench_tx.cpp
  src/wifi_phy.cpp
  src/wifi_frame.cpp
  src/wifi_dsss_rx.cpp
  src/wifi_rf_features.cpp
  src/wifi_fingerprint.cpp
)
target_include_directories(test_bench_tx PRIVATE
  ${CMAKE_SOURCE_DIR}/src
  ${CMAKE_SOURCE_DIR}/src/bench
  ${UHD_INCLUDE_DIRS}
)
target_link_libraries(test_bench_tx PRIVATE
  PkgConfig::KISSFFT
  Threads::Threads
  dl
  ${UHD_LIBRARIES}
)

# LoRa observation semantics and versioned offline IQ capture/replay.
target_sources(band_smoke_test PRIVATE src/lora_observation.cpp src/lora_capture.cpp)
add_executable(test_coordinated_schedule tests/test_coordinated_schedule.cpp
    src/lora_observation.cpp src/lora_capture.cpp src/lora_phy.cpp src/lora_phy_std.cpp)
target_include_directories(test_coordinated_schedule PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR})
target_link_libraries(test_coordinated_schedule PRIVATE PkgConfig::KISSFFT)
target_compile_definitions(test_coordinated_schedule PRIVATE PROJECT_ROOT_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME coordinated_schedule COMMAND test_coordinated_schedule)
add_executable(test_lora_observation tests/test_lora_observation.cpp
    src/lora_observation.cpp src/lora_capture.cpp src/lora_phy.cpp src/lora_phy_std.cpp)
target_include_directories(test_lora_observation PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR})
target_link_libraries(test_lora_observation PRIVATE PkgConfig::KISSFFT)
if(WIFI_EGL_INCLUDE_DIR AND WIFI_EGL_LIBRARY)
  add_executable(test_lora_gui tests/test_lora_gui.cpp src/lora_gui.cpp src/lora_observation.cpp
      src/lora_capture.cpp src/lora_phy.cpp src/lora_phy_std.cpp
      ${IMGUI_DIR}/imgui.cpp ${IMGUI_DIR}/imgui_draw.cpp ${IMGUI_DIR}/imgui_tables.cpp
      ${IMGUI_DIR}/imgui_widgets.cpp ${IMGUI_DIR}/backends/imgui_impl_opengl3.cpp)
  target_include_directories(test_lora_gui PRIVATE ${CMAKE_SOURCE_DIR}/src ${IMGUI_DIR}
      ${WIFI_EGL_INCLUDE_DIR} ${WIFI_JSON_INCLUDE_DIR})
  target_link_libraries(test_lora_gui PRIVATE PkgConfig::KISSFFT OpenGL::GL ${WIFI_EGL_LIBRARY} Threads::Threads dl)
endif()
add_executable(lora_replay tools/lora_replay.cpp src/lora_capture.cpp
    src/lora_observation.cpp src/lora_phy.cpp src/lora_phy_std.cpp)
target_include_directories(lora_replay PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR})
target_link_libraries(lora_replay PRIVATE PkgConfig::KISSFFT)

# ---------------------------------------------------------------------------
# Milestone 2 fixture collection: a dedicated finite receive-only LoRa
# capture tool (EXECUTE_NEXT.md Section 5.3 point 5) - one UsrpCapture
# connect/capture/save/disconnect, using the SAME lora_capture.hpp
# manifest+cf32 format lora_replay/test_lora_observation already load.
# ---------------------------------------------------------------------------
add_executable(lora_capture_cli tools/lora_capture_cli.cpp src/lora_capture.cpp src/sdr_capture.cpp)
target_include_directories(lora_capture_cli PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR} ${UHD_INCLUDE_DIRS})
target_link_libraries(lora_capture_cli PRIVATE Threads::Threads dl ${UHD_LIBRARIES})

# Crops a saved capture to a sample range for fixture curation - pure
# software, no hardware, reuses load/save_lora_capture() directly.
add_executable(lora_capture_crop tools/lora_capture_crop.cpp src/lora_capture.cpp)
target_include_directories(lora_capture_crop PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR})

# Receive-only Wi-Fi IQ fixture collection; independent of LoRa capture tools.
add_executable(wifi_capture_cli tools/wifi_capture_cli.cpp src/sdr_capture.cpp src/wifi_iq_capture.cpp)
target_include_directories(wifi_capture_cli PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR} ${UHD_INCLUDE_DIRS})
target_link_libraries(wifi_capture_cli PRIVATE Threads::Threads dl ${UHD_LIBRARIES})

add_executable(wifi_ofdm_replay tools/wifi_ofdm_replay.cpp src/wifi_ofdm_rx.cpp src/wifi_ldpc.cpp src/wifi_rf_features.cpp src/wifi_phy.cpp src/wifi_frame.cpp src/wifi_iq_capture.cpp)
target_include_directories(wifi_ofdm_replay PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR})
target_link_libraries(wifi_ofdm_replay PRIVATE PkgConfig::KISSFFT)

target_sources(band_smoke_test PRIVATE src/wifi_ofdm_rx.cpp src/wifi_ldpc.cpp src/wifi_rf_features.cpp)

add_executable(test_wifi_ofdm tests/test_wifi_ofdm.cpp src/wifi_ofdm_rx.cpp src/wifi_ldpc.cpp src/wifi_rf_features.cpp
    src/wifi_phy.cpp src/wifi_frame.cpp src/wifi_master.cpp src/wifi_vendor.cpp)
target_include_directories(test_wifi_ofdm PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR})
target_compile_definitions(test_wifi_ofdm PRIVATE PROJECT_ROOT_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_wifi_ofdm PRIVATE PkgConfig::KISSFFT Threads::Threads)
add_executable(test_wifi_ht_payload tests/test_wifi_ht_payload.cpp src/wifi_ofdm_rx.cpp src/wifi_ldpc.cpp src/wifi_rf_features.cpp src/wifi_frame.cpp)
target_include_directories(test_wifi_ht_payload PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_wifi_ht_payload PRIVATE PkgConfig::KISSFFT)

# Shared production LoRa receiver: GUI, live scanner and offline replay.
foreach(target band_smoke_test test_lora_observation lora_replay test_coordinated_schedule)
  target_sources(${target} PRIVATE src/lora_receiver.cpp)
endforeach()
if(TARGET test_lora_gui)
  target_sources(test_lora_gui PRIVATE src/lora_receiver.cpp)
endif()

# Reuse the production scanner's link graph; this tool selects Wi-Fi only.
get_target_property(WIFI_SCAN_SOURCES band_smoke_test SOURCES)
list(REMOVE_ITEM WIFI_SCAN_SOURCES tools/band_smoke_test.cpp)
add_executable(wifi_scan_smoke tools/wifi_scan_smoke.cpp ${WIFI_SCAN_SOURCES})
foreach(property INCLUDE_DIRECTORIES COMPILE_DEFINITIONS LINK_LIBRARIES)
  get_target_property(value band_smoke_test ${property})
  if(value)
    set_target_properties(wifi_scan_smoke PROPERTIES ${property} "${value}")
  endif()
endforeach()

add_executable(test_lora_receiver tests/test_lora_receiver.cpp src/lora_receiver.cpp src/lora_capture.cpp)
target_include_directories(test_lora_receiver PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR})
target_compile_definitions(test_lora_receiver PRIVATE PROJECT_ROOT_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_lora_receiver PRIVATE PkgConfig::KISSFFT)
enable_testing()
if(RFMON_ENABLE_DJI_DRONEID)
  enable_language(C)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  if(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|i.86")
    message(FATAL_ERROR "DJI turbo decoder requires x86 SSSE3; disable RFMON_ENABLE_DJI_DRONEID on other platforms")
  endif()
  add_library(rfmon_drone_turbo SHARED src/drones/turbo_bridge.c
    third_party/drone_turbofec/src/turbo_dec.c
    third_party/drone_turbofec/src/turbo_enc.c
    third_party/drone_turbofec/src/turbo_rate_match.c)
  target_include_directories(rfmon_drone_turbo PRIVATE third_party/drone_turbofec/include)
  target_compile_options(rfmon_drone_turbo PRIVATE -O2 -mssse3)
  target_compile_definitions(rfmon_drone_turbo PRIVATE HAVE_SSE3)
  target_link_libraries(rfmon_drone_turbo PRIVATE m)
  # Pinned passive DSP only; no upstream radio/GUI/transmit targets are imported.
  set(PUNJ ${CMAKE_SOURCE_DIR}/third_party/punjdrone_linux)
  pkg_check_modules(DRONE_FFTW REQUIRED IMPORTED_TARGET fftw3f)
  add_library(rfmon_drone_native_dsp STATIC
    ${PUNJ}/src/dji/params.cpp ${PUNJ}/src/dji/dsp.cpp ${PUNJ}/src/dji/decode.cpp
    ${PUNJ}/src/fec/scrambler.cpp ${PUNJ}/src/fec/turbo.cpp ${PUNJ}/src/proto/frame.cpp
    ${PUNJ}/src/sdr/file_source.cpp ${PUNJ}/src/o4/o4_detector.cpp)
  target_include_directories(rfmon_drone_native_dsp PUBLIC ${PUNJ}/include
    PRIVATE ${PUNJ}/third_party/crcpp ${CMAKE_SOURCE_DIR}/third_party/drone_turbofec/include)
  target_compile_definitions(rfmon_drone_native_dsp PRIVATE DRONEID_USE_FFTW3=1)
  target_link_libraries(rfmon_drone_native_dsp PRIVATE rfmon_drone_turbo PkgConfig::DRONE_FFTW Threads::Threads)
  add_executable(drone_native_worker tools/drone_native_worker.cpp src/drones/droneid_packet.cpp)
  target_include_directories(drone_native_worker PRIVATE ${WIFI_JSON_INCLUDE_DIR} ${CMAKE_SOURCE_DIR}/src)
  target_link_libraries(drone_native_worker PRIVATE rfmon_drone_native_dsp)
  foreach(suite o4_detector resampler)
    add_executable(test_punj_${suite} ${PUNJ}/tests/test_${suite}.cpp)
    target_link_libraries(test_punj_${suite} PRIVATE rfmon_drone_native_dsp)
    add_test(NAME punj_${suite} COMMAND test_punj_${suite})
  endforeach()
  add_library(rfmon_drones STATIC src/drones/detector.cpp src/drones/remote_id.cpp src/drones/droneid_packet.cpp
    src/drones/lightbridge_monitor.cpp)
  target_include_directories(rfmon_drones PUBLIC src ${WIFI_JSON_INCLUDE_DIR})
  target_link_libraries(rfmon_drones PUBLIC Threads::Threads)
  target_compile_definitions(rfmon_drones PRIVATE DETECTOR_PYTHON="${Python3_EXECUTABLE}"
    DETECTOR_SCRIPT="${CMAKE_SOURCE_DIR}/src/drones/python/backend.py"
    DETECTOR_TURBO="$<TARGET_FILE:rfmon_drone_turbo>")
  target_compile_definitions(rfmon_drones PRIVATE DETECTOR_NATIVE="$<TARGET_FILE:drone_native_worker>")
  add_dependencies(rfmon_drones drone_native_worker)
  add_dependencies(rfmon_drones rfmon_drone_turbo)
  add_executable(test_unified_drone_addon tests/test_unified_drone_addon.cpp)
  target_link_libraries(test_unified_drone_addon PRIVATE rfmon_drones)
  add_test(NAME unified_drone_addon COMMAND test_unified_drone_addon)
  add_test(NAME drone_native_worker COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_drone_native_worker.py $<TARGET_FILE:drone_native_worker>)
  set_tests_properties(unified_drone_addon drone_native_worker PROPERTIES TIMEOUT 90)
  target_link_libraries(rf_monitor_gui PRIVATE rfmon_drones)
  target_sources(rf_monitor_gui PRIVATE src/drones/panel.cpp)
  target_compile_definitions(rf_monitor_gui PRIVATE RFMON_ENABLE_DJI_DRONEID=1)
  add_executable(wifi_remote_id_inspect tools/wifi_remote_id_inspect.cpp src/drones/remote_id.cpp)
  target_include_directories(wifi_remote_id_inspect PRIVATE src ${WIFI_JSON_INCLUDE_DIR})
  target_link_libraries(wifi_remote_id_inspect PRIVATE Threads::Threads)
  add_executable(test_remote_id_monitor tests/test_remote_id_monitor.cpp src/drones/remote_id.cpp)
  target_include_directories(test_remote_id_monitor PRIVATE src ${WIFI_JSON_INCLUDE_DIR})
  target_compile_definitions(test_remote_id_monitor PRIVATE PROJECT_ROOT_DIR="${CMAKE_SOURCE_DIR}")
  target_link_libraries(test_remote_id_monitor PRIVATE Threads::Threads)
  add_test(NAME remote_id_monitor COMMAND test_remote_id_monitor)
  add_test(NAME wifi_remote_id COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_wifi_remote_id.py $<TARGET_FILE:wifi_remote_id_inspect>)
  set_tests_properties(wifi_remote_id PROPERTIES TIMEOUT 60)
  add_test(NAME dji_decoder COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/test_dji_decoder.py $<TARGET_FILE:rfmon_drone_turbo>)
  set_tests_properties(dji_decoder PROPERTIES TIMEOUT 180)
  add_executable(test_dji_addon tests/test_dji_addon.cpp src/drones/panel.cpp
    ${IMGUI_DIR}/imgui.cpp ${IMGUI_DIR}/imgui_draw.cpp ${IMGUI_DIR}/imgui_tables.cpp ${IMGUI_DIR}/imgui_widgets.cpp)
  target_include_directories(test_dji_addon PRIVATE ${IMGUI_DIR})
  target_compile_definitions(test_dji_addon PRIVATE PROJECT_ROOT_DIR="${CMAKE_SOURCE_DIR}")
  target_link_libraries(test_dji_addon PRIVATE rfmon_drones rfmon_symbol_timing)
  if(WIFI_EGL_INCLUDE_DIR AND WIFI_EGL_LIBRARY)
    target_sources(test_dji_addon PRIVATE ${IMGUI_DIR}/backends/imgui_impl_opengl3.cpp)
    target_compile_definitions(test_dji_addon PRIVATE DJI_EGL=1)
    target_link_libraries(test_dji_addon PRIVATE OpenGL::GL ${WIFI_EGL_LIBRARY} dl)
  endif()
  add_test(NAME dji_addon COMMAND test_dji_addon)
  set_tests_properties(dji_addon PROPERTIES TIMEOUT 120)
endif()

# ---------------------------------------------------------------------------
# Optional Lightbridge downlink telemetry (docs/LIGHTBRIDGE_UI_INTEGRATION_PLAN.md).
# Lightbridge Studio's decoder sources are compiled here, with this project's compiler and
# flags, into a library that only the worker process links. The source checkout is read only.
# The app itself only spawns the worker (src/drones/lightbridge_monitor.cpp).
# ---------------------------------------------------------------------------
option(RFMON_ENABLE_LIGHTBRIDGE "Build the Lightbridge downlink worker and Drones page support" OFF)
set(LIGHTBRIDGE_SOURCE_DIR "/home/sudeep/Music/lb_decode/apps/lightbridge_studio" CACHE PATH
    "Lightbridge Studio source checkout (read only)")
if(RFMON_ENABLE_LIGHTBRIDGE)
  if(NOT RFMON_ENABLE_DJI_DRONEID)
    message(FATAL_ERROR "RFMON_ENABLE_LIGHTBRIDGE needs RFMON_ENABLE_DJI_DRONEID (the Drones page)")
  endif()
  set(LB_SRC ${LIGHTBRIDGE_SOURCE_DIR})
  if(NOT EXISTS ${LB_SRC}/include/lb/downlink.hpp)
    message(FATAL_ERROR "LIGHTBRIDGE_SOURCE_DIR has no include/lb/downlink.hpp: ${LB_SRC}")
  endif()
  pkg_check_modules(LB_FFTW REQUIRED IMPORTED_TARGET fftw3)
  add_library(rfmon_lb_decoder STATIC
    ${LB_SRC}/src/protocol.cpp ${LB_SRC}/src/telemetry.cpp ${LB_SRC}/src/dsp.cpp ${LB_SRC}/src/sources.cpp
    ${LB_SRC}/src/scan.cpp ${LB_SRC}/src/summary.cpp ${LB_SRC}/src/recording.cpp ${LB_SRC}/src/downlink.cpp
    ${LB_SRC}/src/downlink_fields.cpp ${LB_SRC}/src/aircraft.cpp)
  target_include_directories(rfmon_lb_decoder PUBLIC ${LB_SRC}/include ${WIFI_JSON_INCLUDE_DIR})
  target_link_libraries(rfmon_lb_decoder PUBLIC PkgConfig::LB_FFTW Threads::Threads)
  # Maps and a manifest of what was copied: hashes, and the source commit with its local changes.
  set(LB_MAP_DIR ${CMAKE_BINARY_DIR}/lightbridge_profiles)
  execute_process(COMMAND git -C ${LB_SRC} rev-parse HEAD OUTPUT_VARIABLE LB_COMMIT OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
  execute_process(COMMAND git -C ${LB_SRC} diff HEAD -- . OUTPUT_VARIABLE LB_DIFF ERROR_QUIET)
  string(SHA256 LB_DIFF_HASH "${LB_DIFF}")
  set(LB_MANIFEST_MAPS "")
  foreach(map downlink_slot_map downlink_qpsk_map downlink_qam64_map)
    if(EXISTS ${LB_SRC}/profiles/${map}.bin)
      configure_file(${LB_SRC}/profiles/${map}.bin ${LB_MAP_DIR}/${map}.bin COPYONLY)
      file(SHA256 ${LB_SRC}/profiles/${map}.bin LB_HASH)
      if(LB_MANIFEST_MAPS)
        string(APPEND LB_MANIFEST_MAPS ",\n")
      endif()
      string(APPEND LB_MANIFEST_MAPS "    \"${map}\": {\"sha256\": \"${LB_HASH}\"}")
    endif()
  endforeach()
  file(WRITE ${LB_MAP_DIR}/manifest.json "{\n  \"source\": \"${LB_SRC}\",\n  \"commit\": \"${LB_COMMIT}\",\n"
       "  \"local_diff_sha256\": \"${LB_DIFF_HASH}\",\n  \"maps\": {\n${LB_MANIFEST_MAPS}\n  }\n}\n")
  add_executable(lightbridge_worker tools/lightbridge_worker.cpp)
  target_link_libraries(lightbridge_worker PRIVATE rfmon_lb_decoder)
  # Studio's own offline decoder, built from the same sources: the parity reference.
  add_executable(lightbridge_downlink_ref ${LB_SRC}/src/downlink_cli.cpp)
  target_link_libraries(lightbridge_downlink_ref PRIVATE rfmon_lb_decoder)
  add_executable(lightbridge_replay tools/lightbridge_replay.cpp)
  target_include_directories(lightbridge_replay PRIVATE ${WIFI_JSON_INCLUDE_DIR})
  set(LB_RUNTIME_DEFINITIONS RFMON_LIGHTBRIDGE_WORKER="$<TARGET_FILE:lightbridge_worker>"
      RFMON_LIGHTBRIDGE_MAPS="${LB_MAP_DIR}" RFMON_LIGHTBRIDGE_MANIFEST="${LB_MAP_DIR}/manifest.json")
  target_compile_definitions(rf_monitor_gui PRIVATE ${LB_RUNTIME_DEFINITIONS})
  add_dependencies(rf_monitor_gui lightbridge_worker)
  add_executable(test_lightbridge_monitor tests/test_lightbridge_monitor.cpp)
  target_link_libraries(test_lightbridge_monitor PRIVATE rfmon_drones)
  target_compile_definitions(test_lightbridge_monitor PRIVATE ${LB_RUNTIME_DEFINITIONS})
  add_dependencies(test_lightbridge_monitor lightbridge_worker)
  add_test(NAME lightbridge_monitor COMMAND test_lightbridge_monitor)
  set_tests_properties(lightbridge_monitor PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77)
endif()
add_test(NAME lora_receiver COMMAND test_lora_receiver)
add_test(NAME lora_observation COMMAND test_lora_observation)

# ---------------------------------------------------------------------------
# Passive Wi-Fi security monitor - general 802.11 MAC frame parser (work
# package A, docs/WIFI_SECURITY_IMPLEMENTATION_PLAN.md). Pure byte logic, no
# radio. src/security/ is NOT covered by the src/*.cpp glob above, so every
# consumer lists these sources explicitly. Test vectors are independently
# generated (zlib CRC-32) and field-checked against tshark; see the test file.
# ---------------------------------------------------------------------------
set(WIFI_SECURITY_FRAME_SOURCES src/security/wifi_mac_frame.cpp src/wifi_frame.cpp)
add_executable(test_wifi_security_frame tests/test_wifi_security_frame.cpp ${WIFI_SECURITY_FRAME_SOURCES})
add_executable(wifi_frame_inspect tools/wifi_frame_inspect.cpp ${WIFI_SECURITY_FRAME_SOURCES})
foreach(target test_wifi_security_frame wifi_frame_inspect)
  target_include_directories(${target} PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR})
endforeach()
target_compile_definitions(test_wifi_security_frame PRIVATE PROJECT_ROOT_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME wifi_security_frame COMMAND test_wifi_security_frame)
# The production scanner names the frame type of every FCS-valid MPDU with
# this parser (package A step 3), so each target that compiles scanner.cpp
# needs it. wifi_scan_smoke copied band_smoke_test's source list earlier, so
# it is listed separately. The DSSS test checks decoded frames with it too.
# Package A step 4: the scanner also feeds the security monitor (event
# contracts, NDJSON I/O, consumer state, queue/recorder thread).
set(WIFI_SECURITY_MONITOR_SOURCES
  src/security/wifi_mac_frame.cpp
  src/security/wifi_frame_event.cpp
  src/security/wifi_security_io.cpp
  src/security/wifi_security_state.cpp
  src/security/wifi_security_baseline.cpp
  src/security/wifi_security_incidents.cpp
  src/security/wifi_security_flood.cpp src/security/wifi_security_beacon_replay.cpp src/security/wifi_security_transactions.cpp src/security/wifi_security_rf_identity.cpp
  src/security/wifi_security_monitor.cpp)
foreach(target rf_monitor_gui band_smoke_test wifi_scan_smoke)
  target_sources(${target} PRIVATE ${WIFI_SECURITY_MONITOR_SOURCES})
  target_include_directories(${target} PRIVATE ${WIFI_JSON_INCLUDE_DIR})
endforeach()
target_sources(test_wifi_dsss_rx PRIVATE src/security/wifi_mac_frame.cpp)

# Offline security runner (package A step 4): replays monitor recordings or
# receive-only IQ manifests through the same pipeline/state, no radio.
set(WIFI_SECURITY_OFFLINE_SOURCES ${WIFI_SECURITY_MONITOR_SOURCES}
  src/wifi_frame.cpp src/wifi_phy.cpp src/wifi_dsss_rx.cpp src/wifi_ofdm_rx.cpp src/wifi_ldpc.cpp src/wifi_rf_features.cpp)
add_executable(wifi_security_replay tools/wifi_security_replay.cpp src/wifi_iq_capture.cpp ${WIFI_SECURITY_OFFLINE_SOURCES})
add_executable(test_wifi_security_events tests/test_wifi_security_events.cpp ${WIFI_SECURITY_OFFLINE_SOURCES})
foreach(target wifi_security_replay test_wifi_security_events)
  target_include_directories(${target} PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR})
  target_link_libraries(${target} PRIVATE PkgConfig::KISSFFT Threads::Threads)
endforeach()
target_compile_definitions(test_wifi_security_events PRIVATE PROJECT_ROOT_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME wifi_security_events COMMAND test_wifi_security_events)

# Package B: parallel pipeline determinism, timeline, baselines, incidents,
# monitor persistence (docs/WIFI_SECURITY_IMPLEMENTATION_PLAN.md).
add_executable(test_wifi_security_baseline tests/test_wifi_security_baseline.cpp ${WIFI_SECURITY_OFFLINE_SOURCES})
target_include_directories(test_wifi_security_baseline PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR})
target_link_libraries(test_wifi_security_baseline PRIVATE PkgConfig::KISSFFT Threads::Threads)
target_compile_definitions(test_wifi_security_baseline PRIVATE PROJECT_ROOT_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME wifi_security_baseline COMMAND test_wifi_security_baseline)

# Wi-Fi capture/processing overlap (package B): the ordered processing lane
# and a radio-free equivalence test of Scanner's inline vs lane processing.
add_executable(test_serial_lane tests/test_serial_lane.cpp)
target_include_directories(test_serial_lane PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_serial_lane PRIVATE Threads::Threads)
add_test(NAME serial_lane COMMAND test_serial_lane)

# Bounded Wi-Fi enrolment consumer; the GUI glob already includes it.
foreach(target band_smoke_test wifi_scan_smoke)
  target_sources(${target} PRIVATE src/wifi_enrolment.cpp)
endforeach()

get_target_property(SCANNER_TEST_SOURCES band_smoke_test SOURCES)
list(REMOVE_ITEM SCANNER_TEST_SOURCES tools/band_smoke_test.cpp)
add_executable(test_scanner_wifi_lane tests/test_scanner_wifi_lane.cpp ${SCANNER_TEST_SOURCES})
foreach(property INCLUDE_DIRECTORIES COMPILE_DEFINITIONS LINK_LIBRARIES)
  get_target_property(value band_smoke_test ${property})
  if(value)
    set_target_properties(test_scanner_wifi_lane PROPERTIES ${property} "${value}")
  endif()
endforeach()
add_test(NAME scanner_wifi_lane COMMAND test_scanner_wifi_lane)

add_executable(test_wifi_security_flood tests/test_wifi_security_flood.cpp ${WIFI_SECURITY_OFFLINE_SOURCES})
target_include_directories(test_wifi_security_flood PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR})
target_link_libraries(test_wifi_security_flood PRIVATE PkgConfig::KISSFFT Threads::Threads)
add_test(NAME wifi_security_flood COMMAND test_wifi_security_flood)

add_executable(test_wifi_security_beacon_replay tests/test_wifi_security_beacon_replay.cpp ${WIFI_SECURITY_OFFLINE_SOURCES})
target_include_directories(test_wifi_security_beacon_replay PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR})
target_link_libraries(test_wifi_security_beacon_replay PRIVATE PkgConfig::KISSFFT Threads::Threads)
add_test(NAME wifi_security_beacon_replay COMMAND test_wifi_security_beacon_replay)

# Shared radio-free capture provenance and LoRa security evidence foundation.
foreach(target rf_monitor_gui band_smoke_test wifi_scan_smoke test_scanner_wifi_lane)
  target_sources(${target} PRIVATE src/security/lora_security.cpp src/security/lora_rules.cpp src/lora_channelizer.cpp)
endforeach()
if(TARGET test_lora_gui)
  target_sources(test_lora_gui PRIVATE src/security/lora_security.cpp src/security/lora_rules.cpp src/lora_export.cpp)
endif()
# Keyless LoRaWAN rules and the LoRa listen channel planner - pure software.
add_executable(test_lora_rules tests/test_lora_rules.cpp src/security/lora_rules.cpp)
target_include_directories(test_lora_rules PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME lora_rules COMMAND test_lora_rules)
add_executable(test_lora_channelizer tests/test_lora_channelizer.cpp src/lora_channelizer.cpp)
target_include_directories(test_lora_channelizer PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_lora_channelizer PRIVATE PkgConfig::KISSFFT Threads::Threads)
add_test(NAME lora_channelizer COMMAND test_lora_channelizer)
add_executable(test_lora_decimator tests/test_lora_decimator.cpp)
target_include_directories(test_lora_decimator PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME lora_decimator COMMAND test_lora_decimator)
add_executable(test_lora_channel_plan tests/test_lora_channel_plan.cpp)
target_include_directories(test_lora_channel_plan PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME lora_channel_plan COMMAND test_lora_channel_plan)
add_executable(lora_security_replay tools/lora_security_replay.cpp src/security/lora_security.cpp
    src/lora_capture.cpp src/lora_observation.cpp src/lora_receiver.cpp src/lora_phy.cpp src/lora_phy_std.cpp)
target_include_directories(lora_security_replay PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR})
target_link_libraries(lora_security_replay PRIVATE PkgConfig::KISSFFT Threads::Threads)
add_executable(test_capture_provenance tests/test_capture_provenance.cpp src/wifi_iq_capture.cpp
    src/lora_capture.cpp src/security/wifi_frame_event.cpp)
target_include_directories(test_capture_provenance PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR})
add_test(NAME capture_provenance COMMAND test_capture_provenance)
add_executable(test_lora_security tests/test_lora_security.cpp src/security/lora_security.cpp src/lora_capture.cpp
    src/lora_observation.cpp src/lora_receiver.cpp src/lora_phy.cpp src/lora_phy_std.cpp)
target_include_directories(test_lora_security PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR})
target_compile_definitions(test_lora_security PRIVATE PROJECT_ROOT_DIR="${CMAKE_SOURCE_DIR}")
target_link_libraries(test_lora_security PRIVATE PkgConfig::KISSFFT Threads::Threads)
add_test(NAME lora_security COMMAND test_lora_security)
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
  add_test(NAME wifi_security_transactions COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_SOURCE_DIR}/tests/test_wifi_security_transactions.py $<TARGET_FILE:wifi_security_replay>)
  add_test(NAME security_replay_cli COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_SOURCE_DIR}/tests/test_security_replay_cli.py ${CMAKE_SOURCE_DIR} ${CMAKE_BINARY_DIR})
endif()
get_target_property(LORA_SCANNER_TEST_SOURCES test_scanner_wifi_lane SOURCES)
list(REMOVE_ITEM LORA_SCANNER_TEST_SOURCES tests/test_scanner_wifi_lane.cpp)
# Receive-only live check of the Bluetooth LE / 802.15.4 decoders (not a ctest).
add_executable(shortrange_live_check tools/shortrange_live_check.cpp ${LORA_SCANNER_TEST_SOURCES})
foreach(property INCLUDE_DIRECTORIES COMPILE_DEFINITIONS LINK_LIBRARIES)
  get_target_property(value test_scanner_wifi_lane ${property})
  if(value)
    set_target_properties(shortrange_live_check PROPERTIES ${property} "${value}")
  endif()
endforeach()
target_link_libraries(shortrange_live_check PRIVATE rfmon_shortrange)
# Receive-only live check of 802.11n/ac/ax header reporting (not a ctest).
add_executable(wifi_phy_formats_check tools/wifi_phy_formats_check.cpp ${LORA_SCANNER_TEST_SOURCES})
foreach(property INCLUDE_DIRECTORIES COMPILE_DEFINITIONS LINK_LIBRARIES)
  get_target_property(value test_scanner_wifi_lane ${property})
  if(value)
    set_target_properties(wifi_phy_formats_check PROPERTIES ${property} "${value}")
  endif()
endforeach()
add_executable(test_scanner_coordinated tests/test_scanner_coordinated.cpp ${LORA_SCANNER_TEST_SOURCES})
foreach(property INCLUDE_DIRECTORIES COMPILE_DEFINITIONS LINK_LIBRARIES)
  get_target_property(value test_scanner_wifi_lane ${property})
  if(value)
    set_target_properties(test_scanner_coordinated PROPERTIES ${property} "${value}")
  endif()
endforeach()
add_test(NAME scanner_coordinated COMMAND test_scanner_coordinated)
set_tests_properties(scanner_coordinated PROPERTIES TIMEOUT 180)
# Lightbridge end to end through the Scanner with a playback radio (needs the worker).
if(RFMON_ENABLE_LIGHTBRIDGE)
  add_executable(test_lightbridge_scanner tests/test_lightbridge_scanner.cpp ${LORA_SCANNER_TEST_SOURCES})
  foreach(property INCLUDE_DIRECTORIES COMPILE_DEFINITIONS LINK_LIBRARIES)
    get_target_property(value test_scanner_wifi_lane ${property})
    if(value)
      set_target_properties(test_lightbridge_scanner PROPERTIES ${property} "${value}")
    endif()
  endforeach()
  target_link_libraries(test_lightbridge_scanner PRIVATE rfmon_drones rfmon_symbol_timing)
  target_compile_definitions(test_lightbridge_scanner PRIVATE ${LB_RUNTIME_DEFINITIONS})
  add_dependencies(test_lightbridge_scanner lightbridge_worker)
  add_test(NAME lightbridge_scanner COMMAND test_lightbridge_scanner)
  set_tests_properties(lightbridge_scanner PROPERTIES TIMEOUT 300 SKIP_RETURN_CODE 77)
endif()
# Receive-only live check of coordinated mode on the real receiver (not a ctest).
if(TARGET rfmon_drones)
  add_executable(coordinated_live_check tools/coordinated_live_check.cpp ${LORA_SCANNER_TEST_SOURCES} src/ml_inference.cpp)
  foreach(property INCLUDE_DIRECTORIES COMPILE_DEFINITIONS LINK_LIBRARIES)
    get_target_property(value test_scanner_wifi_lane ${property})
    if(value)
      set_target_properties(coordinated_live_check PROPERTIES ${property} "${value}")
    endif()
  endforeach()
  target_link_libraries(coordinated_live_check PRIVATE rfmon_drones rfmon_shortrange)
  if(WIFI_EGL_INCLUDE_DIR AND WIFI_EGL_LIBRARY)
    add_executable(test_coordinated_panel tests/test_coordinated_panel.cpp ${LORA_SCANNER_TEST_SOURCES}
      src/coordinated_panel.cpp src/drones_page.cpp src/drones/panel.cpp src/shortrange/panel.cpp src/wifi_vendor.cpp
      src/gui/app_shell.cpp src/ml_inference.cpp src/ml_panel.cpp
      ${IMGUI_DIR}/imgui.cpp ${IMGUI_DIR}/imgui_draw.cpp ${IMGUI_DIR}/imgui_tables.cpp
      ${IMGUI_DIR}/imgui_widgets.cpp ${IMGUI_DIR}/backends/imgui_impl_opengl3.cpp)
    foreach(property INCLUDE_DIRECTORIES COMPILE_DEFINITIONS LINK_LIBRARIES)
      get_target_property(value test_scanner_wifi_lane ${property})
      if(value)
        set_target_properties(test_coordinated_panel PROPERTIES ${property} "${value}")
      endif()
    endforeach()
    target_include_directories(test_coordinated_panel PRIVATE ${IMGUI_DIR} ${WIFI_EGL_INCLUDE_DIR})
    target_compile_definitions(test_coordinated_panel PRIVATE RFMON_ENABLE_DJI_DRONEID=1)
    target_link_libraries(test_coordinated_panel PRIVATE rfmon_drones rfmon_shortrange OpenGL::GL ${WIFI_EGL_LIBRARY} dl)
    add_test(NAME coordinated_panel COMMAND test_coordinated_panel)
    set_tests_properties(coordinated_panel PROPERTIES TIMEOUT 120)
    # Offline replay of a live run's drone offset log through the rows and the page's grouping.
    add_executable(drone_log_replay tools/drone_log_replay.cpp ${LORA_SCANNER_TEST_SOURCES}
      src/coordinated_panel.cpp src/drones_page.cpp src/drones/panel.cpp src/shortrange/panel.cpp src/wifi_vendor.cpp
      src/gui/app_shell.cpp src/ml_inference.cpp src/ml_panel.cpp
      ${IMGUI_DIR}/imgui.cpp ${IMGUI_DIR}/imgui_draw.cpp ${IMGUI_DIR}/imgui_tables.cpp
      ${IMGUI_DIR}/imgui_widgets.cpp ${IMGUI_DIR}/backends/imgui_impl_opengl3.cpp)
    foreach(property INCLUDE_DIRECTORIES COMPILE_DEFINITIONS LINK_LIBRARIES)
      get_target_property(value test_scanner_wifi_lane ${property})
      if(value)
        set_target_properties(drone_log_replay PROPERTIES ${property} "${value}")
      endif()
    endforeach()
    target_include_directories(drone_log_replay PRIVATE ${IMGUI_DIR} ${WIFI_EGL_INCLUDE_DIR} ${WIFI_JSON_INCLUDE_DIR})
    target_compile_definitions(drone_log_replay PRIVATE RFMON_ENABLE_DJI_DRONEID=1)
    target_link_libraries(drone_log_replay PRIVATE rfmon_drones rfmon_shortrange OpenGL::GL ${WIFI_EGL_LIBRARY} dl)
  endif()
endif()
add_executable(test_scanner_lora_security tests/test_scanner_lora_security.cpp ${LORA_SCANNER_TEST_SOURCES})
foreach(property INCLUDE_DIRECTORIES COMPILE_DEFINITIONS LINK_LIBRARIES)
  get_target_property(value test_scanner_wifi_lane ${property})
  if(value)
    set_target_properties(test_scanner_lora_security PROPERTIES ${property} "${value}")
  endif()
endforeach()
add_test(NAME scanner_lora_security COMMAND test_scanner_lora_security)
# Live LoRa tab check on the real receiver with isolated stores (not a ctest).
add_executable(lora_live_check tools/lora_live_check.cpp ${LORA_SCANNER_TEST_SOURCES} src/lora_export.cpp)
foreach(property INCLUDE_DIRECTORIES COMPILE_DEFINITIONS LINK_LIBRARIES)
  get_target_property(value test_scanner_wifi_lane ${property})
  if(value)
    set_target_properties(lora_live_check PROPERTIES ${property} "${value}")
  endif()
endforeach()
# Radio-free LoRa wideband processing benchmark (tools/lora_bench.cpp).
add_executable(lora_bench tools/lora_bench.cpp ${LORA_SCANNER_TEST_SOURCES})
foreach(property INCLUDE_DIRECTORIES COMPILE_DEFINITIONS LINK_LIBRARIES)
  get_target_property(value test_scanner_wifi_lane ${property})
  if(value)
    set_target_properties(lora_bench PROPERTIES ${property} "${value}")
  endif()
endforeach()
# Finite hardware check of the LoRa lane with isolated identity/evidence stores.
add_executable(lora_scan_smoke tools/lora_scan_smoke.cpp ${LORA_SCANNER_TEST_SOURCES})
foreach(property INCLUDE_DIRECTORIES COMPILE_DEFINITIONS LINK_LIBRARIES)
  get_target_property(value test_scanner_wifi_lane ${property})
  if(value)
    set_target_properties(lora_scan_smoke PROPERTIES ${property} "${value}")
  endif()
endforeach()

# Optional cyclostationary components, excluded from the default application.
option(RFMON_BUILD_CYCLO_OFFLINE "Build standalone cyclostationary IQ tools" OFF)
option(RFMON_ENABLE_WIFI_CYCLO_SHADOW "Build experimental default-off Wi-Fi DSP sidecar" OFF)
if(RFMON_BUILD_CYCLO_OFFLINE OR RFMON_ENABLE_WIFI_CYCLO_SHADOW)
  add_subdirectory(tools/cyclostationary)
endif()
if(RFMON_ENABLE_WIFI_CYCLO_SHADOW)
  foreach(target rf_monitor_gui band_smoke_test wifi_scan_smoke test_scanner_wifi_lane
                 test_scanner_lora_security lora_scan_smoke)
    target_compile_definitions(${target} PRIVATE RFMON_ENABLE_WIFI_CYCLO_SHADOW=1)
    target_link_libraries(${target} PRIVATE rfmon_cyclo_offline)
  endforeach()
  target_sources(rf_monitor_gui PRIVATE src/cyclostationary/panel.cpp)
  add_executable(test_cyclo_panel tests/test_cyclo_panel.cpp src/cyclostationary/panel.cpp
    ${IMGUI_DIR}/imgui.cpp ${IMGUI_DIR}/imgui_draw.cpp ${IMGUI_DIR}/imgui_tables.cpp ${IMGUI_DIR}/imgui_widgets.cpp)
  target_include_directories(test_cyclo_panel PRIVATE ${CMAKE_SOURCE_DIR}/src ${IMGUI_DIR})
  target_link_libraries(test_cyclo_panel PRIVATE rfmon_cyclo_offline)
  add_test(NAME cyclostationary_panel COMMAND test_cyclo_panel)
endif()

# UI-only navigation qualification; no Scanner, SDR, worker or persisted store.
if(WIFI_EGL_INCLUDE_DIR AND WIFI_EGL_LIBRARY)
  add_executable(test_gui_shell tests/test_gui_shell.cpp src/gui/app_shell.cpp
    src/gui/rf_workspace.cpp src/gui/protocol_icon.cpp src/ml_inference.cpp src/ml_panel.cpp src/device_inventory.cpp src/device_inventory_panel.cpp src/wifi_frame.cpp
    ${IMGUI_DIR}/imgui.cpp ${IMGUI_DIR}/imgui_draw.cpp ${IMGUI_DIR}/imgui_tables.cpp
    ${IMGUI_DIR}/imgui_widgets.cpp ${IMGUI_DIR}/backends/imgui_impl_opengl3.cpp)
  target_include_directories(test_gui_shell PRIVATE ${CMAKE_SOURCE_DIR}/src ${IMGUI_DIR} ${WIFI_EGL_INCLUDE_DIR})
  target_link_libraries(test_gui_shell PRIVATE OpenGL::GL ${WIFI_EGL_LIBRARY} dl)
  target_link_libraries(test_gui_shell PRIVATE Threads::Threads rfmon_shortrange)
  target_compile_definitions(test_gui_shell PRIVATE PROJECT_ROOT_DIR="${CMAKE_SOURCE_DIR}")
  add_test(NAME gui_shell COMMAND test_gui_shell)
endif()
# Offline evaluation of whole-frame RF features for sender verification
# (RF fingerprint plan, phase A). Receive-only; reads IQ captures.
add_executable(wifi_rf_auth_eval tools/wifi_rf_auth_eval.cpp src/wifi_phy.cpp src/wifi_ofdm_rx.cpp src/wifi_ldpc.cpp
  src/wifi_rf_features.cpp src/wifi_frame.cpp src/wifi_dsss_rx.cpp src/security/wifi_mac_frame.cpp
  src/security/wifi_security_rf_identity.cpp src/security/wifi_security_incidents.cpp src/security/wifi_frame_event.cpp
  src/security/wifi_security_io.cpp)
target_include_directories(wifi_rf_auth_eval PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR})
target_link_libraries(wifi_rf_auth_eval PRIVATE PkgConfig::KISSFFT Threads::Threads)

add_executable(test_wifi_rf_features tests/test_wifi_rf_features.cpp src/wifi_rf_features.cpp)
target_include_directories(test_wifi_rf_features PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME wifi_rf_features COMMAND test_wifi_rf_features)

# Combined device list (Overview): builders and filters, no GUI.
add_executable(test_device_inventory tests/test_device_inventory.cpp src/device_inventory.cpp src/wifi_frame.cpp)
target_include_directories(test_device_inventory PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR})
target_link_libraries(test_device_inventory PRIVATE rfmon_shortrange)
add_test(NAME device_inventory COMMAND test_device_inventory)

add_executable(test_ml_inference tests/test_ml_inference.cpp src/ml_inference.cpp)
target_include_directories(test_ml_inference PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(test_ml_inference PRIVATE Threads::Threads)
add_test(NAME ml_inference COMMAND test_ml_inference "${CMAKE_SOURCE_DIR}/tests/fixtures/ml_worker.py")
add_executable(ml_inference_probe tools/ml_inference_probe.cpp src/ml_inference.cpp)
target_include_directories(ml_inference_probe PRIVATE ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(ml_inference_probe PRIVATE Threads::Threads)

if(TARGET test_wifi_gui)
  add_test(NAME wifi_gui COMMAND test_wifi_gui)
  set_tests_properties(wifi_gui PROPERTIES ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1")
endif()
if(TARGET test_lora_gui)
  add_test(NAME lora_gui COMMAND test_lora_gui)
  set_tests_properties(lora_gui PROPERTIES ENVIRONMENT "LIBGL_ALWAYS_SOFTWARE=1")
endif()

# Persistent Wi-Fi enrolment: isolated stores and independently framed traffic.
add_executable(test_wifi_enrolment tests/test_wifi_enrolment.cpp src/wifi_enrolment.cpp
    src/wifi_master.cpp src/wifi_vendor.cpp src/wifi_frame.cpp
    src/security/wifi_mac_frame.cpp src/security/wifi_frame_event.cpp)
target_include_directories(test_wifi_enrolment PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR})
target_link_libraries(test_wifi_enrolment PRIVATE Threads::Threads)
add_test(NAME wifi_enrolment COMMAND test_wifi_enrolment)

# Keep the original radio-free DSP/decoder checks in the regular regression
# suite as well; previously these executables were built but never run by CTest.
foreach(check dsp lora_phy lora_phy_std wifi_phy wifi_frame wifi_dsss_rx wifi_stress
              fingerprint wifi_fingerprint wifi_master registry lora_master wifi_identity bench_tx)
  add_test(NAME ${check} COMMAND test_${check})
endforeach()
add_test(NAME wifi_ofdm COMMAND test_wifi_ofdm ${CMAKE_SOURCE_DIR}/tests/fixtures/wifi_ofdm)
add_test(NAME wifi_ht_payload COMMAND test_wifi_ht_payload)
if(Python3_Interpreter_FOUND)
  add_test(NAME lora_payload_replay COMMAND ${Python3_EXECUTABLE}
    ${CMAKE_SOURCE_DIR}/tools/validation/validate_lora_payloads.py
    --fixtures ${CMAKE_SOURCE_DIR}/tests/fixtures/lora_sx1262 --tool $<TARGET_FILE:lora_replay>)
endif()
set_tests_properties(wifi_enrolment PROPERTIES TIMEOUT 90)

add_executable(test_wifi_rf_identity tests/test_wifi_rf_identity.cpp ${WIFI_SECURITY_OFFLINE_SOURCES})
target_include_directories(test_wifi_rf_identity PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR})
target_link_libraries(test_wifi_rf_identity PRIVATE PkgConfig::KISSFFT Threads::Threads)
add_test(NAME wifi_rf_identity COMMAND test_wifi_rf_identity)

# 802.11a/g transmit-waveform generator for the RF identity CFO-match test.
add_executable(wifi_tx_gen tools/wifi_tx_gen.cpp src/wifi_phy.cpp src/wifi_ofdm_rx.cpp src/wifi_ldpc.cpp
  src/wifi_rf_features.cpp src/wifi_frame.cpp src/wifi_dsss_rx.cpp src/security/wifi_mac_frame.cpp)
target_include_directories(wifi_tx_gen PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR})
target_link_libraries(wifi_tx_gen PRIVATE PkgConfig::KISSFFT Threads::Threads)

add_library(rfmon_symbol_timing STATIC
  src/drones/symbol_timing.cpp src/drones/symbol_timing_monitor.cpp src/drones/link_clock.cpp)
target_include_directories(rfmon_symbol_timing PUBLIC ${CMAKE_SOURCE_DIR}/src)
target_link_libraries(rfmon_symbol_timing PUBLIC PkgConfig::KISSFFT Threads::Threads)
target_link_libraries(rf_monitor_gui PRIVATE rfmon_symbol_timing)
add_executable(test_symbol_timing tests/test_symbol_timing.cpp)
target_link_libraries(test_symbol_timing PRIVATE rfmon_symbol_timing)
target_include_directories(test_symbol_timing PRIVATE ${WIFI_JSON_INCLUDE_DIR})
add_test(NAME symbol_timing COMMAND test_symbol_timing)
add_test(NAME symbol_timing_parity COMMAND test_symbol_timing "${CMAKE_SOURCE_DIR}")
set_tests_properties(symbol_timing_parity PROPERTIES SKIP_RETURN_CODE 77)
add_executable(test_link_clock tests/test_link_clock.cpp)
target_link_libraries(test_link_clock PRIVATE rfmon_symbol_timing)
add_test(NAME link_clock COMMAND test_link_clock)

add_executable(test_drone_evidence_claims tests/test_drone_evidence_claims.cpp)
target_link_libraries(test_drone_evidence_claims PRIVATE rfmon_symbol_timing)
target_include_directories(test_drone_evidence_claims PRIVATE ${WIFI_JSON_INCLUDE_DIR})
add_test(NAME drone_evidence_claims COMMAND test_drone_evidence_claims)
add_executable(test_carrier_offset tests/test_carrier_offset.cpp)
target_link_libraries(test_carrier_offset PRIVATE rfmon_symbol_timing)
target_include_directories(test_carrier_offset PRIVATE ${WIFI_JSON_INCLUDE_DIR})
add_test(NAME carrier_offset COMMAND test_carrier_offset)
# Band bar on the Drones page: segments, coverage spans, row marks, label stacking (header-only).
add_executable(test_band_bar tests/test_band_bar.cpp)
target_link_libraries(test_band_bar PRIVATE rfmon_symbol_timing)
target_include_directories(test_band_bar PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR})
add_test(NAME band_bar COMMAND test_band_bar)
add_executable(test_drone_model_verdict tests/test_drone_model_verdict.cpp)
target_link_libraries(test_drone_model_verdict PRIVATE rfmon_symbol_timing)
target_include_directories(test_drone_model_verdict PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR})
add_test(NAME drone_model_verdict COMMAND test_drone_model_verdict)

# Universal classifier claims in the Drones view (plan stage D3-D5; header-only).
add_executable(test_drone_universal_claim tests/test_drone_universal_claim.cpp)
target_link_libraries(test_drone_universal_claim PRIVATE rfmon_symbol_timing)
target_include_directories(test_drone_universal_claim PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR})
add_test(NAME drone_universal_claim COMMAND test_drone_universal_claim)
# E1: replay a recorded X310 session through the app's classifier path (not a ctest; needs a package).
add_executable(drone_session_replay tools/drone_session_replay.cpp src/ml_inference.cpp)
target_link_libraries(drone_session_replay PRIVATE rfmon_symbol_timing Threads::Threads)
target_include_directories(drone_session_replay PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR})

# DroneID packet contract (pure byte/JSON handling; no decoder or radio).
add_executable(test_droneid_packet tests/test_droneid_packet.cpp src/drones/droneid_packet.cpp)
target_include_directories(test_droneid_packet PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR})
add_test(NAME droneid_packet COMMAND test_droneid_packet)
add_executable(test_droneid_followup tests/test_droneid_followup.cpp)
target_include_directories(test_droneid_followup PRIVATE ${CMAKE_SOURCE_DIR}/src)
add_test(NAME droneid_followup COMMAND test_droneid_followup)
if(TARGET coordinated_live_check)
  target_link_libraries(coordinated_live_check PRIVATE rfmon_symbol_timing)
  if(RFMON_ENABLE_LIGHTBRIDGE)
    target_compile_definitions(coordinated_live_check PRIVATE ${LB_RUNTIME_DEFINITIONS})
    add_dependencies(coordinated_live_check lightbridge_worker)
  endif()
endif()

add_executable(test_labelled_recorder tests/test_labelled_recorder.cpp)
target_link_libraries(test_labelled_recorder PRIVATE rfmon_symbol_timing Threads::Threads)
target_include_directories(test_labelled_recorder PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR})
add_test(NAME labelled_recorder COMMAND test_labelled_recorder)
add_executable(test_drone_tracks tests/test_drone_tracks.cpp)
target_link_libraries(test_drone_tracks PRIVATE rfmon_symbol_timing)
target_include_directories(test_drone_tracks PRIVATE ${WIFI_JSON_INCLUDE_DIR})
add_test(NAME drone_tracks COMMAND test_drone_tracks)
# Lightbridge downlink in the app without the decoder: state, rows, verdict, band bar, follow-up.
add_executable(test_lightbridge tests/test_lightbridge.cpp)
target_link_libraries(test_lightbridge PRIVATE rfmon_symbol_timing)
target_include_directories(test_lightbridge PRIVATE ${CMAKE_SOURCE_DIR}/src ${WIFI_JSON_INCLUDE_DIR})
target_compile_definitions(test_lightbridge PRIVATE PROJECT_ROOT_DIR="${CMAKE_SOURCE_DIR}")
add_test(NAME lightbridge COMMAND test_lightbridge)

# Offline fixed-block parity adapter for universal-classifier measured facts.
add_executable(drone_symbol_timing_probe tools/drone_symbol_timing_probe.cpp)
target_link_libraries(drone_symbol_timing_probe PRIVATE rfmon_symbol_timing)
target_include_directories(drone_symbol_timing_probe PRIVATE ${WIFI_JSON_INCLUDE_DIR})
# Offline check of the link clock (crystal ppm from symbol timing) on recorded IQ.
add_executable(drone_link_clock_check tools/drone_link_clock_check.cpp)
target_link_libraries(drone_link_clock_check PRIVATE rfmon_symbol_timing)
target_include_directories(drone_link_clock_check PRIVATE ${WIFI_JSON_INCLUDE_DIR})
# Offline check of carrier-offset measurements on a recorded session (link grid; DroneID with the DJI decoder).
add_executable(drone_carrier_offset_check tools/drone_carrier_offset_check.cpp)
target_link_libraries(drone_carrier_offset_check PRIVATE rfmon_symbol_timing)
target_include_directories(drone_carrier_offset_check PRIVATE ${WIFI_JSON_INCLUDE_DIR})
if(TARGET rfmon_drone_native_dsp)
  target_sources(drone_carrier_offset_check PRIVATE src/drones/droneid_packet.cpp)
  target_link_libraries(drone_carrier_offset_check PRIVATE rfmon_drone_native_dsp)
  target_compile_definitions(drone_carrier_offset_check PRIVATE RFMON_CARRIER_CHECK_DRONEID=1)
endif()
# Offline check of the link measurements on wideband drone recordings (public datasets, own sessions):
# 20 MSps views as the scanner captures them, timing group, link clock, DroneID; offset-log lines out.
if(TARGET rfmon_drone_native_dsp)
  add_executable(drone_corpus_check tools/drone_corpus_check.cpp src/drones/droneid_packet.cpp)
  target_link_libraries(drone_corpus_check PRIVATE rfmon_symbol_timing rfmon_drone_native_dsp PkgConfig::DRONE_FFTW)
  target_include_directories(drone_corpus_check PRIVATE ${WIFI_JSON_INCLUDE_DIR})
  target_compile_definitions(drone_corpus_check PRIVATE RFMON_CORPUS_CHECK_DRONEID=1)
endif()

add_executable(test_four_band tests/test_four_band.cpp src/wifi_vendor.cpp)
target_link_libraries(test_four_band PRIVATE rfmon_shortrange)
add_test(NAME four_band COMMAND test_four_band)
