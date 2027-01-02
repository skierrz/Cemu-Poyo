cmake_minimum_required(VERSION 3.21.1)

option(ENABLE_VCPKG "Enable the vcpkg package manager" ON)
option(MACOS_BUNDLE "The executable when built on macOS will be created as an application bundle" OFF)
option(ALLOW_PORTABLE "Allow Cemu to be run in portable mode" ON)
option(CEMU_BUILD_TESTS "Build Cemu regression tests" OFF)
if(CEMU_BUILD_TESTS)
	enable_testing()
endif()

# used by CI script to set version:
set(EMULATOR_VERSION_MAJOR "0" CACHE STRING "")
set(EMULATOR_VERSION_MINOR "0" CACHE STRING "")
set(EMULATOR_VERSION_PATCH "0" CACHE STRING "")

set(THREADS_PREFER_PTHREAD_FLAG true) # needs to be set before vcpkg

file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/generated")
execute_process(
		COMMAND "${CMAKE_COMMAND}"
			"-DGIT_DIR=${CMAKE_CURRENT_LIST_DIR}"
			"-DOUT=${CMAKE_BINARY_DIR}/generated/git_hash.h"
			-P "${CMAKE_CURRENT_LIST_DIR}/cmake/UpdateGitHash.cmake"
)
add_custom_target(cemu_git_hash ALL
		COMMAND "${CMAKE_COMMAND}"
			"-DGIT_DIR=${CMAKE_CURRENT_LIST_DIR}"
			"-DOUT=${CMAKE_BINARY_DIR}/generated/git_hash.h"
			-P "${CMAKE_CURRENT_LIST_DIR}/cmake/UpdateGitHash.cmake"
		BYPRODUCTS "${CMAKE_BINARY_DIR}/generated/git_hash.h"
		COMMENT "Updating git commit hash header"
)

if (ENABLE_VCPKG)
	# check if vcpkg is shallow and unshallow it if necessary
	execute_process(
	COMMAND git rev-parse --is-shallow-repository
	WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}/dependencies/vcpkg
	OUTPUT_VARIABLE is_vcpkg_shallow
	OUTPUT_STRIP_TRAILING_WHITESPACE
    )

	if(is_vcpkg_shallow STREQUAL "true")
		message(STATUS "vcpkg is shallow. Unshallowing it now...")
		execute_process(
			COMMAND git fetch --unshallow
			WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/dependencies/vcpkg"
			RESULT_VARIABLE result
			OUTPUT_VARIABLE output
		)
	endif()

	if(UNIX AND NOT APPLE)
		set(VCPKG_OVERLAY_PORTS "${CMAKE_CURRENT_LIST_DIR}/dependencies/vcpkg_overlay_ports_linux;${CMAKE_CURRENT_LIST_DIR}/dependencies/vcpkg_overlay_ports")
	elseif(APPLE)
		set(CMAKE_OSX_DEPLOYMENT_TARGET "13.4" CACHE STRING "Minimum macOS deployment target")
		set(VCPKG_OVERLAY_PORTS "${CMAKE_CURRENT_LIST_DIR}/dependencies/vcpkg_overlay_ports_mac;${CMAKE_CURRENT_LIST_DIR}/dependencies/vcpkg_overlay_ports")
		if(NOT DEFINED VCPKG_OVERLAY_TRIPLETS OR "${VCPKG_OVERLAY_TRIPLETS}" STREQUAL "")
			set(VCPKG_OVERLAY_TRIPLETS "${CMAKE_CURRENT_LIST_DIR}/dependencies/vcpkg_overlay_triplets_mac" CACHE STRING "macOS vcpkg overlay triplets")
		endif()
	else()
		set(VCPKG_OVERLAY_PORTS "${CMAKE_CURRENT_LIST_DIR}/dependencies/vcpkg_overlay_ports_win;${CMAKE_CURRENT_LIST_DIR}/dependencies/vcpkg_overlay_ports")
	endif()
	set(CMAKE_TOOLCHAIN_FILE "${CMAKE_CURRENT_SOURCE_DIR}/dependencies/vcpkg/scripts/buildsystems/vcpkg.cmake"
		CACHE STRING "Vcpkg toolchain file")
	# Set this so that all the various find_package() calls don't need an explicit
	# CONFIG option
	set(CMAKE_FIND_PACKAGE_PREFER_CONFIG TRUE)
	if (WIN32)
		set(VCPKG_TARGET_TRIPLET "x64-windows-static" CACHE STRING "")
	endif()
endif()

project(Cemu VERSION 2.0.0)

if(WIN32 AND ENABLE_VCPKG AND NOT PKG_CONFIG_EXECUTABLE)
	if(VCPKG_HOST_TRIPLET)
		set(_vcpkg_host_triplet "${VCPKG_HOST_TRIPLET}")
	else()
		set(_vcpkg_host_triplet "x64-windows")
	endif()
	set(_vcpkg_pkgconf "${VCPKG_INSTALLED_DIR}/${_vcpkg_host_triplet}/tools/pkgconf/pkgconf.exe")
	if(EXISTS "${_vcpkg_pkgconf}")
		set(PKG_CONFIG_EXECUTABLE "${_vcpkg_pkgconf}" CACHE FILEPATH "pkg-config executable from vcpkg")
	endif()
endif()

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_compile_definitions($<$<CONFIG:Debug>:CEMU_DEBUG_ASSERT>) # if build type is debug, set CEMU_DEBUG_ASSERT

add_definitions(-DEMULATOR_VERSION_MAJOR=${EMULATOR_VERSION_MAJOR})
add_definitions(-DEMULATOR_VERSION_MINOR=${EMULATOR_VERSION_MINOR})
add_definitions(-DEMULATOR_VERSION_PATCH=${EMULATOR_VERSION_PATCH})

set_property(GLOBAL PROPERTY USE_FOLDERS ON)

# enable link time optimization for release builds
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO ON)

if (MSVC)
	if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
		message(FATAL_ERROR "Cemu-Poyo requires Clang (clang-cl) on Windows because dependencies/poyo requires Clang. Reconfigure with -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl (see README.md).")
	endif()
	# Cemu and its vcpkg triplet use the static Windows CRT.
	set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	set_property(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} PROPERTY VS_STARTUP_PROJECT CemuBin)
	# floating point model: precise, fiber safe optimizations
	add_compile_options(/EHsc /fp:precise)
	if (CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
		get_filename_component(CEMU_LINKER_NAME "${CMAKE_LINKER}" NAME_WE)
		string(TOLOWER "${CEMU_LINKER_NAME}" CEMU_LINKER_NAME_LOWER)
		if(CEMU_LINKER_NAME_LOWER STREQUAL "link")
			# Microsoft's linker can consume MSVC /GL libraries, but cannot link Clang's LLVM bitcode.
			set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE OFF)
			set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELWITHDEBINFO OFF)
		endif()
		# Speeds up static linking (especially helpful in incremental compilation)
		if((CMAKE_LINKER MATCHES ".*lld-link.*") AND (CMAKE_AR MATCHES ".*llvm-lib.*"))
			set_property(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} PROPERTY STATIC_LIBRARY_OPTIONS /llvmlibthin)
		endif()
		# Strip local source/build paths from __FILE__ and debug metadata in Release builds.
		add_compile_options(
			"$<$<AND:$<COMPILE_LANGUAGE:C,CXX>,$<CONFIG:Release,RelWithDebInfo>>:/clang:-ffile-prefix-map=${CMAKE_SOURCE_DIR}=cemu-poyo>"
			"$<$<AND:$<COMPILE_LANGUAGE:C,CXX>,$<CONFIG:Release,RelWithDebInfo>>:/clang:-ffile-prefix-map=${CMAKE_BINARY_DIR}=cemu-build>"
		)
		if(DEFINED VCPKG_INSTALLED_DIR AND NOT "${VCPKG_INSTALLED_DIR}" STREQUAL "")
			add_compile_options(
				"$<$<AND:$<COMPILE_LANGUAGE:C,CXX>,$<CONFIG:Release,RelWithDebInfo>>:/clang:-ffile-prefix-map=${VCPKG_INSTALLED_DIR}=cemu-vcpkg>"
			)
		endif()
  	else()
	  add_compile_options(/GT)
	  add_compile_options(
		"$<$<AND:$<COMPILE_LANGUAGE:C,CXX>,$<CONFIG:Release,RelWithDebInfo>>:/d1trimfile:${CMAKE_SOURCE_DIR}\\>"
		"$<$<AND:$<COMPILE_LANGUAGE:C,CXX>,$<CONFIG:Release,RelWithDebInfo>>:/d1trimfile:${CMAKE_BINARY_DIR}\\>"
	  )
	endif()
	# enable additional optimization flags for release builds
	add_compile_options($<$<CONFIG:Release,RelWithDebInfo>:/Oi>) # enable intrinsic functions
	add_compile_options($<$<CONFIG:Release,RelWithDebInfo>:/Ot>) # favor speed
endif()

if(CMAKE_GENERATOR STREQUAL "Xcode")
	set_property(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} PROPERTY XCODE_STARTUP_PROJECT CemuBin)
endif()

if (APPLE)
    enable_language(OBJC OBJCXX)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "13.4")
    # Xcode 26 / macOS 26 SDK removed deprecated AGL.framework; keep any transitive OpenGL probes clean.
    if(NOT DEFINED WrapOpenGL_AGL AND CMAKE_OSX_SYSROOT AND EXISTS "${CMAKE_OSX_SYSROOT}/System/Library/Frameworks/OpenGL.framework")
        set(WrapOpenGL_AGL "${CMAKE_OSX_SYSROOT}/System/Library/Frameworks/OpenGL.framework" CACHE FILEPATH "OpenGL fallback for removed AGL.framework")
    endif()
endif()

if (UNIX AND NOT APPLE)
	option(ENABLE_WAYLAND "Build with Wayland support" ON)
	option(ENABLE_FERAL_GAMEMODE "Enables Feral Interactive GameMode Support" ON)
	option(ENABLE_BLUEZ "Build with Bluez support" ON)
endif()

if (APPLE)
    set(ENABLE_METAL_DEFAULT ON)
	set(ENABLE_OPENGL_DEFAULT OFF)
else()
    set(ENABLE_METAL_DEFAULT OFF)
	set(ENABLE_OPENGL_DEFAULT ON)
endif()

option(ENABLE_OPENGL "Enables the OpenGL backend" ${ENABLE_OPENGL_DEFAULT})
option(ENABLE_VULKAN "Enables the Vulkan backend" ON)
option(ENABLE_METAL "Enables the Metal backend" ${ENABLE_METAL_DEFAULT})
option(ENABLE_DISCORD_RPC "Enables the Discord Rich Presence feature" ON)

if (ENABLE_METAL AND NOT APPLE)
    message(FATAL_ERROR "Metal backend is only supported on Apple platforms")
endif()

# input backends
if (WIN32)
	option(ENABLE_XINPUT "Enables the usage of XInput" ON)
	option(ENABLE_DIRECTINPUT "Enables the usage of DirectInput" ON)
	add_compile_definitions(HAS_DIRECTINPUT)
endif()

option(ENABLE_HIDAPI "Build with HIDAPI" ON)
option(ENABLE_SDL "Enables the SDLController backend" ON)
option(ENABLE_LIBUSB "Build with libusb support" ON)

if (ENABLE_LIBUSB)
	add_compile_definitions(HAS_LIBUSB HAS_GAMECUBE=1)
endif()

# audio backends
if (WIN32)
	option(ENABLE_DIRECTAUDIO "Enables the directaudio backend" ON)
	option(ENABLE_XAUDIO "Enables the xaudio backend" ON)
endif()
option(ENABLE_CUBEB "Enabled cubeb backend" ON)

option(ENABLE_WXWIDGETS "Build with wxWidgets UI (Currently required)" ON)

find_package(Threads REQUIRED)
find_package(CURL REQUIRED)

# Unified cross-platform link dependencies for 4Glory online/HTTP/crypto targets (Windows, Linux, macOS).
# Zero WinHTTP: all three platforms use Cemu's CURL::libcurl transport.
add_library(CemuForGloryPlatformDeps INTERFACE)
target_link_libraries(CemuForGloryPlatformDeps INTERFACE
	CURL::libcurl
	${CMAKE_DL_LIBS}
	$<$<PLATFORM_ID:Windows>:ws2_32;bcrypt;advapi32>
)

if(NOT MSVC)
	add_compile_options(
		"$<$<CONFIG:Release>:-ffile-prefix-map=${CMAKE_SOURCE_DIR}=cemu-poyo>"
		"$<$<CONFIG:Release>:-ffile-prefix-map=${CMAKE_BINARY_DIR}=cemu-build>"
	)
	if(DEFINED FORGLORY_SMASH4_ONLINE_DIR AND NOT "${FORGLORY_SMASH4_ONLINE_DIR}" STREQUAL "")
		add_compile_options("$<$<CONFIG:Release>:-ffile-prefix-map=${FORGLORY_SMASH4_ONLINE_DIR}=smash4_online>")
	endif()
	if(DEFINED VCPKG_INSTALLED_DIR AND NOT "${VCPKG_INSTALLED_DIR}" STREQUAL "")
		add_compile_options("$<$<CONFIG:Release>:-ffile-prefix-map=${VCPKG_INSTALLED_DIR}=cemu-vcpkg>")
	endif()
	if(APPLE)
		add_compile_options("$<$<CONFIG:Release>:-ffile-prefix-map=/Users/runner=ci>")
		add_link_options("$<$<CONFIG:Release>:-Wl,-oso_prefix,/Users/runner/>")
	endif()
endif()
find_package(pugixml REQUIRED)
find_package(RapidJSON REQUIRED)
find_package(Boost COMPONENTS program_options filesystem nowide REQUIRED)
find_package(libzip REQUIRED)
find_package(glslang REQUIRED)
find_package(ZLIB MODULE REQUIRED)
find_package(zstd MODULE REQUIRED) # MODULE so that zstd::zstd is available
find_package(OpenSSL COMPONENTS Crypto SSL REQUIRED)
find_package(glm REQUIRED)
find_package(fmt 12.1 REQUIRED)
find_package(PNG MODULE REQUIRED)

if(ENABLE_SDL)
	find_package(SDL3 REQUIRED CONFIG REQUIRED COMPONENTS SDL3)
	add_compile_definitions(HAS_SDL)
endif()

# glslang versions older than 11.11.0 define targets without a namespace
if (NOT TARGET glslang::SPIRV AND TARGET SPIRV)
	add_library(glslang::SPIRV ALIAS SPIRV)
endif()

if (UNIX AND NOT APPLE)
	find_package(X11 REQUIRED)
	if (ENABLE_WAYLAND)
		find_package(Wayland REQUIRED Client)
		find_package(WaylandScanner REQUIRED)
		find_package(WaylandProtocols 1.15 REQUIRED)

		ecm_add_wayland_client_protocol(WAYLAND_PROTOCOL_SRCS
			PROTOCOL "${WaylandProtocols_DATADIR}/stable/viewporter/viewporter.xml"
			BASENAME viewporter)
		add_library(CemuWaylandProtocols STATIC ${WAYLAND_PROTOCOL_SRCS})
		target_include_directories(CemuWaylandProtocols PUBLIC "${CMAKE_CURRENT_BINARY_DIR}")
		target_include_directories(CemuWaylandProtocols PRIVATE ${Wayland_INCLUDE_DIRS})
		add_compile_definitions(HAS_WAYLAND)
	endif()
	find_package(GTK3 REQUIRED)

	if(ENABLE_BLUEZ)
		find_package(bluez REQUIRED)
		set(HAS_WIIMOTE ON)
		add_compile_definitions(HAS_BLUEZ)
	endif()

endif()

if (ENABLE_VULKAN)
	include_directories("dependencies/Vulkan-Headers/include")
	add_compile_definitions(ENABLE_VULKAN)
	add_compile_definitions(VK_NO_PROTOTYPES)
endif()

if (ENABLE_OPENGL)
	find_package(OpenGL REQUIRED)
	add_compile_definitions(ENABLE_OPENGL)
endif()

if (ENABLE_METAL)
    include_directories(${CMAKE_SOURCE_DIR}/dependencies/metal-cpp)

    add_compile_definitions(ENABLE_METAL)
endif()

if (ENABLE_DISCORD_RPC)
	add_compile_definitions(ENABLE_DISCORD_RPC)
endif()

if (ENABLE_HIDAPI)
	set(HAS_WIIMOTE ON)
	add_compile_definitions(HAS_HIDAPI)
endif ()

if (HAS_WIIMOTE)
	add_compile_definitions(HAS_WIIMOTE=1)
endif ()

if(UNIX AND NOT APPLE)
	if(ENABLE_FERAL_GAMEMODE)
		add_compile_definitions(ENABLE_FERAL_GAMEMODE)
		add_subdirectory(dependencies/gamemode EXCLUDE_FROM_ALL)
		target_include_directories(gamemode INTERFACE ./dependencies/gamemode/lib)
	endif()
endif()

if (ENABLE_WXWIDGETS)
	find_package(wxWidgets 3.3 REQUIRED COMPONENTS base core gl propgrid xrc)
endif()

if (ENABLE_CUBEB)
	if (NOT ENABLE_VCPKG)
	    find_package(cubeb)
	endif()
	if (NOT cubeb_FOUND)
		option(BUILD_TESTS "" OFF)
		option(BUILD_TOOLS "" OFF)
		option(BUNDLE_SPEEX "" OFF)
		set(USE_WINMM OFF CACHE BOOL "")
		add_subdirectory("dependencies/cubeb" EXCLUDE_FROM_ALL SYSTEM)
		set_property(TARGET cubeb PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
		add_library(cubeb::cubeb ALIAS cubeb)
	endif()
	add_compile_definitions("HAS_CUBEB=1")
endif()

add_subdirectory("dependencies/ih264d" EXCLUDE_FROM_ALL)

if (CMAKE_OSX_ARCHITECTURES)
	set(CEMU_ARCHITECTURE ${CMAKE_OSX_ARCHITECTURES})
else()
	set(CEMU_ARCHITECTURE ${CMAKE_SYSTEM_PROCESSOR})
endif()
if(CEMU_ARCHITECTURE MATCHES "(aarch64)|(AARCH64)|(arm64)|(ARM64)")
	add_subdirectory("dependencies/xbyak_aarch64" EXCLUDE_FROM_ALL)
endif()

find_package(ZArchive QUIET)
if (NOT ZArchive_FOUND)
	add_subdirectory("dependencies/ZArchive" EXCLUDE_FROM_ALL)
endif()

set(POYO_WIIU ON CACHE BOOL "" FORCE)
set(POYO_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(POYO_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(POYO_WERROR OFF CACHE BOOL "" FORCE)
add_subdirectory("dependencies/poyo" EXCLUDE_FROM_ALL)

option(ENABLE_4GLORY_PLUGIN "Mount standardized libs/smash4_online + libwiiunet behind OnlinePlugin::IPlugin" ON)
if(EXISTS "${CMAKE_SOURCE_DIR}/../4glory/libs/smash4_online/CMakeLists.txt")
  set(_forglory_default_s4_dir "${CMAKE_SOURCE_DIR}/../4glory/libs/smash4_online")
else()
  set(_forglory_default_s4_dir "${CMAKE_SOURCE_DIR}/../sm4shnet/libs/smash4_online")
endif()
set(FORGLORY_SMASH4_ONLINE_DIR "${_forglory_default_s4_dir}" CACHE PATH "Path to shared libs/smash4_online library")

if(ENABLE_4GLORY_PLUGIN)
	set(WIIUNET_BUILD_TESTS ${CEMU_BUILD_TESTS} CACHE BOOL "" FORCE)
	add_subdirectory("dependencies/wiiunet" EXCLUDE_FROM_ALL)
	if(MSVC)
		set_property(TARGET wiiunet_rollback_core PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
		set_property(TARGET wiiunet_transport PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
		if(TARGET wiiunet_core_test)
			set_property(TARGET wiiunet_core_test PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
		endif()
	endif()
	if(TARGET wiiunet_core_test)
		set_property(TARGET wiiunet_core_test PROPERTY EXCLUDE_FROM_ALL FALSE)
	endif()

	get_filename_component(_forglory_s4_dir "${FORGLORY_SMASH4_ONLINE_DIR}" REALPATH)
	if(NOT EXISTS "${_forglory_s4_dir}/CMakeLists.txt")
		message(FATAL_ERROR "ENABLE_4GLORY_PLUGIN=ON requires valid FORGLORY_SMASH4_ONLINE_DIR (missing CMakeLists.txt at '${_forglory_s4_dir}')")
	endif()
	if(MSVC AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
		add_compile_options(
			"$<$<AND:$<COMPILE_LANGUAGE:C,CXX>,$<CONFIG:Release,RelWithDebInfo>>:/clang:-ffile-prefix-map=${_forglory_s4_dir}=smash4-online>"
		)
	endif()
	set(SMASH4_ONLINE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
	set(SMASH4_ONLINE_BUILD_UI ON CACHE BOOL "" FORCE)
	set(SMASH4_ONLINE_WITH_IMGUI ON CACHE BOOL "" FORCE)
	set(SMASH4_ONLINE_IMGUI_INCLUDE_DIR "${CMAKE_SOURCE_DIR}/dependencies/imgui" CACHE PATH "" FORCE)
	set(SMASH4_ONLINE_WERROR OFF CACHE BOOL "" FORCE)
	set(SMASH4_ONLINE_ZLIB_TARGET ZLIB::ZLIB CACHE STRING "" FORCE)
	add_subdirectory("${_forglory_s4_dir}" "${CMAKE_BINARY_DIR}/forglory_smash4_online" EXCLUDE_FROM_ALL)
	foreach(_s4_ui_tgt IN ITEMS smash4_online_ui smash4_online_orchestrator)
		if(TARGET ${_s4_ui_tgt})
			target_compile_definitions(${_s4_ui_tgt} PRIVATE SMASH4_ONLINE_WITH_IMGUI=1)
			target_include_directories(${_s4_ui_tgt} PRIVATE "${CMAKE_SOURCE_DIR}/dependencies/imgui")
		endif()
	endforeach()
	if(MSVC)
		foreach(_s4_tgt IN ITEMS smash4_online_core smash4_online_ui smash4_online_orchestrator)
			if(TARGET ${_s4_tgt})
				set_property(TARGET ${_s4_tgt} PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
			endif()
		endforeach()
	endif()
endif()

if(CEMU_BUILD_TESTS AND WIN32)
	add_executable(CemuWindowsGuestMemoryTest tests/WindowsGuestMemoryTest.cpp)
	target_link_libraries(CemuWindowsGuestMemoryTest PRIVATE poyo_mem)
	add_test(NAME CemuWindowsGuestMemory COMMAND CemuWindowsGuestMemoryTest)
endif()

if(CEMU_BUILD_TESTS AND ENABLE_4GLORY_PLUGIN)
	add_library(CemuTestImguiObj OBJECT
		dependencies/imgui/imgui.cpp
		dependencies/imgui/imgui_draw.cpp
		dependencies/imgui/imgui_tables.cpp
		dependencies/imgui/imgui_widgets.cpp
	)
	target_include_directories(CemuTestImguiObj PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/dependencies/imgui
	)
	if(MSVC)
		set_property(TARGET CemuTestImguiObj PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()

	add_executable(CemuForGloryPluginTest
		tests/forglory_plugin_test.cpp
		src/Cafe/Online/OnlinePlugin.cpp
		src/Cafe/Online/ForGlory/ForGlorySmash4HostAdapter.cpp
		src/Cafe/Online/ForGlory/WiiuNetAdapter.cpp
		$<TARGET_OBJECTS:CemuTestImguiObj>
	)
	target_compile_definitions(CemuForGloryPluginTest PRIVATE CEMU_ONLINE_PLUGIN_NO_BUILTINS=1 ENABLE_4GLORY_PLUGIN=1 FORGLORY_HOST_ADAPTER_STANDALONE=1)
	target_include_directories(CemuForGloryPluginTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
		${CMAKE_CURRENT_SOURCE_DIR}/dependencies/imgui
	)
	target_link_libraries(CemuForGloryPluginTest PRIVATE
		smash4_online::all
		wiiunet::rollback_core
		wiiunet::transport
		wiiunet::smash4_compat
		CemuForGloryPlatformDeps
	)
	if(MSVC)
		set_property(TARGET CemuForGloryPluginTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuForGloryPlugin COMMAND CemuForGloryPluginTest)
	set_tests_properties(CemuForGloryPlugin PROPERTIES ENVIRONMENT "FORGLORY_LOOPBACK_BIND=1")
endif()

if(CEMU_BUILD_TESTS)
	add_executable(CemuRollbackCodeCaveSpansTest
		tests/rollback_codecave_spans_test.cpp
	)
	target_include_directories(CemuRollbackCodeCaveSpansTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	if(MSVC)
		set_property(TARGET CemuRollbackCodeCaveSpansTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuRollbackCodeCaveSpans COMMAND CemuRollbackCodeCaveSpansTest)
endif()

set(NO_ASIO_BUILD ON CACHE BOOL "" FORCE)
set(BUILD_DOCS OFF CACHE BOOL "" FORCE)
add_subdirectory("dependencies/gekkonet/GekkoLib" EXCLUDE_FROM_ALL)
if(MSVC)
	set_property(TARGET GekkoNet PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
add_subdirectory("dependencies/brawlonline" EXCLUDE_FROM_ALL)

if(CEMU_BUILD_TESTS AND ENABLE_4GLORY_PLUGIN)
	add_library(CemuTestCoreBackendObj OBJECT
		src/Cafe/Online/BrawlOnlineCoreAdapter.cpp
		src/Cafe/Online/ForGlory/CoreBackendMmSocket.cpp
		src/Cafe/Online/ForGlory/CoreBackendNatTraversal.cpp
		src/Cafe/Online/ForGlory/CoreBackendTransport.cpp
		src/Cafe/Online/ForGlory/CoreBackendMatchmaking.cpp
		src/Cafe/Online/ForGlory/CoreBackendIpc.cpp
		src/Cafe/Online/ForGlory/CoreBackendFeatures.cpp
		src/Cafe/Online/ForGlory/CoreBackendReplay.cpp
		src/Cafe/Online/ForGlory/CoreBackendSpectate.cpp
		src/Cafe/Online/ForGlory/CoreBackendRoomWatch.cpp
		src/Cafe/Online/ForGlory/CurlHttp.cpp
		src/Cafe/Online/ForGlory/ForGloryChatCrypto.cpp
		src/Cafe/Online/ForGlory/ForGloryChatClient.cpp
		src/Cafe/Online/ForGlory/ForGloryChatText.cpp
		src/Cafe/Online/ForGlory/WiiuNetAdapter.cpp
	)
	target_compile_definitions(CemuTestCoreBackendObj PRIVATE ENABLE_4GLORY_PLUGIN=1)
	target_include_directories(CemuTestCoreBackendObj PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuTestCoreBackendObj PRIVATE
		smash4_online::all
		wiiunet::rollback_core
		wiiunet::transport
		wiiunet::smash4_compat
		brawlonline::picojson
		brawlonline::monocypher
		CemuForGloryPlatformDeps
	)
	if(MSVC)
		set_property(TARGET CemuTestCoreBackendObj PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()

	add_executable(CemuForGloryCurlHttpTest
		tests/forglory_curl_http_test.cpp
		src/Cafe/Online/ForGlory/CurlHttp.cpp
		src/Cafe/Online/ForGlory/ForGloryChatCrypto.cpp
		src/Cafe/Online/ForGlory/ForGloryChatClient.cpp
		src/Cafe/Online/ForGlory/ForGloryChatText.cpp
	)
	target_compile_definitions(CemuForGloryCurlHttpTest PRIVATE ENABLE_4GLORY_PLUGIN=1)
	target_include_directories(CemuForGloryCurlHttpTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuForGloryCurlHttpTest PRIVATE
		smash4_online::all
		brawlonline::picojson
		brawlonline::monocypher
		CemuForGloryPlatformDeps
	)
	if(MSVC)
		set_property(TARGET CemuForGloryCurlHttpTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuForGloryCurlHttp COMMAND CemuForGloryCurlHttpTest)

	add_executable(CemuBellaForGloryIntegrationTest
		tests/bella_forglory_integration_test.cpp
		src/Cafe/Online/Smash4/Smash4Persistence.cpp
		$<TARGET_OBJECTS:CemuTestCoreBackendObj>
	)
	target_compile_definitions(CemuBellaForGloryIntegrationTest PRIVATE
		ENABLE_4GLORY_PLUGIN=1
		CEMU_REPO_ROOT_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
	)
	target_include_directories(CemuBellaForGloryIntegrationTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuBellaForGloryIntegrationTest PRIVATE
		smash4_online::all
		wiiunet::rollback_core
		wiiunet::transport
		wiiunet::smash4_compat
		brawlonline::picojson
		brawlonline::monocypher
		CemuForGloryPlatformDeps
	)
	if(MSVC)
		set_property(TARGET CemuBellaForGloryIntegrationTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuBellaForGloryIntegration COMMAND CemuBellaForGloryIntegrationTest)
	set_tests_properties(CemuBellaForGloryIntegration PROPERTIES ENVIRONMENT "FORGLORY_LOOPBACK_BIND=1")

	add_executable(CemuRollbackHighRttRegressionTest
		tests/rollback_high_rtt_regression_test.cpp
		src/Cafe/Online/ForGlory/WiiuNetAdapter.cpp
	)
	target_compile_definitions(CemuRollbackHighRttRegressionTest PRIVATE ENABLE_4GLORY_PLUGIN=1)
	target_include_directories(CemuRollbackHighRttRegressionTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuRollbackHighRttRegressionTest PRIVATE
		smash4_online::core
		wiiunet::rollback_core
		wiiunet::transport
		wiiunet::smash4_compat
		CemuForGloryPlatformDeps
	)
	if(MSVC)
		set_property(TARGET CemuRollbackHighRttRegressionTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuRollbackHighRttRegression COMMAND CemuRollbackHighRttRegressionTest)
	set_tests_properties(CemuRollbackHighRttRegression PROPERTIES ENVIRONMENT "FORGLORY_LOOPBACK_BIND=1")

	add_executable(CemuWiimoteNativeInputTest
		tests/wiimote_native_input_test.cpp
		$<TARGET_OBJECTS:CemuTestCoreBackendObj>
	)
	target_compile_definitions(CemuWiimoteNativeInputTest PRIVATE ENABLE_4GLORY_PLUGIN=1)
	target_include_directories(CemuWiimoteNativeInputTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuWiimoteNativeInputTest PRIVATE
		smash4_online::all
		wiiunet::rollback_core
		wiiunet::transport
		wiiunet::smash4_compat
		brawlonline::picojson
		brawlonline::monocypher
		CemuForGloryPlatformDeps
	)
	if(MSVC)
		set_property(TARGET CemuWiimoteNativeInputTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuWiimoteNativeInput COMMAND CemuWiimoteNativeInputTest)
	set_tests_properties(CemuWiimoteNativeInput PROPERTIES ENVIRONMENT "FORGLORY_LOOPBACK_BIND=1")

	add_executable(CemuForGloryChatUiTest
		tests/forglory_online_chat_ui_test.cpp
		src/Cafe/Online/ForGlory/ForGloryOnlineChatUi.cpp
		src/Cafe/Online/ForGlory/ForGloryChatText.cpp
		$<TARGET_OBJECTS:CemuTestImguiObj>
	)
	target_compile_definitions(CemuForGloryChatUiTest PRIVATE ENABLE_4GLORY_PLUGIN=1)
	target_include_directories(CemuForGloryChatUiTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
		${CMAKE_CURRENT_SOURCE_DIR}/dependencies/imgui
	)
	target_link_libraries(CemuForGloryChatUiTest PRIVATE
		smash4_online::core
		fmt::fmt
	)
	if(MSVC)
		set_property(TARGET CemuForGloryChatUiTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuForGloryChatUi COMMAND CemuForGloryChatUiTest)

	add_executable(CemuForGloryInputDisplayTest
		tests/forglory_input_display_test.cpp
		src/Cafe/Online/ForGlory/ForGloryInputDisplayUi.cpp
		$<TARGET_OBJECTS:CemuTestImguiObj>
	)
	target_compile_definitions(CemuForGloryInputDisplayTest PRIVATE ENABLE_4GLORY_PLUGIN=1)
	target_include_directories(CemuForGloryInputDisplayTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
		${CMAKE_CURRENT_SOURCE_DIR}/dependencies/imgui
	)
	target_link_libraries(CemuForGloryInputDisplayTest PRIVATE
		smash4_online::core
	)
	if(MSVC)
		set_property(TARGET CemuForGloryInputDisplayTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuForGloryInputDisplay COMMAND CemuForGloryInputDisplayTest)

	add_executable(CemuForGloryChatCryptoTest
		tests/forglory_chat_crypto_test.cpp
		src/Cafe/Online/ForGlory/CurlHttp.cpp
		src/Cafe/Online/ForGlory/ForGloryChatCrypto.cpp
		src/Cafe/Online/ForGlory/ForGloryChatClient.cpp
		src/Cafe/Online/ForGlory/ForGloryChatText.cpp
	)
	target_compile_definitions(CemuForGloryChatCryptoTest PRIVATE ENABLE_4GLORY_PLUGIN=1)
	target_include_directories(CemuForGloryChatCryptoTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuForGloryChatCryptoTest PRIVATE
		smash4_online::all
		brawlonline::picojson
		brawlonline::monocypher
		CemuForGloryPlatformDeps
	)
	if(MSVC)
		set_property(TARGET CemuForGloryChatCryptoTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuForGloryChatCrypto COMMAND CemuForGloryChatCryptoTest)
	set_tests_properties(CemuForGloryChatCrypto PROPERTIES ENVIRONMENT "FORGLORY_LOOPBACK_BIND=1")

	add_executable(CemuNatTraversalWiringTest
		tests/nat_traversal_wiring_test.cpp
		$<TARGET_OBJECTS:CemuTestCoreBackendObj>
	)
	target_compile_definitions(CemuNatTraversalWiringTest PRIVATE
		ENABLE_4GLORY_PLUGIN=1
		CEMU_REPO_ROOT_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
	)
	target_include_directories(CemuNatTraversalWiringTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuNatTraversalWiringTest PRIVATE
		smash4_online::all
		wiiunet::rollback_core
		wiiunet::transport
		wiiunet::smash4_compat
		brawlonline::picojson
		brawlonline::monocypher
		CemuForGloryPlatformDeps
	)
	if(MSVC)
		set_property(TARGET CemuNatTraversalWiringTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuNatTraversalWiring COMMAND CemuNatTraversalWiringTest)
	set_tests_properties(CemuNatTraversalWiring PROPERTIES ENVIRONMENT "FORGLORY_LOOPBACK_BIND=1")

	add_executable(CemuNatPunchSimTest
		tests/nat_punch_sim_test.cpp
		$<TARGET_OBJECTS:CemuTestCoreBackendObj>
	)
	target_compile_definitions(CemuNatPunchSimTest PRIVATE ENABLE_4GLORY_PLUGIN=1)
	target_include_directories(CemuNatPunchSimTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuNatPunchSimTest PRIVATE
		smash4_online::all
		wiiunet::rollback_core
		wiiunet::transport
		wiiunet::smash4_compat
		brawlonline::picojson
		brawlonline::monocypher
		CemuForGloryPlatformDeps
	)
	if(MSVC)
		set_property(TARGET CemuNatPunchSimTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuNatPunchSim COMMAND CemuNatPunchSimTest)
	set_tests_properties(CemuNatPunchSim PROPERTIES ENVIRONMENT "FORGLORY_LOOPBACK_BIND=1")

	add_executable(CemuRollbackSev0RegressionTest
		tests/rollback_sev0_regression_test.cpp
		$<TARGET_OBJECTS:CemuTestCoreBackendObj>
	)
	target_compile_definitions(CemuRollbackSev0RegressionTest PRIVATE
		ENABLE_4GLORY_PLUGIN=1
		CEMU_REPO_ROOT_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
	)
	target_include_directories(CemuRollbackSev0RegressionTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuRollbackSev0RegressionTest PRIVATE
		smash4_online::all
		wiiunet::rollback_core
		wiiunet::transport
		wiiunet::smash4_compat
		brawlonline::picojson
		brawlonline::monocypher
		CemuForGloryPlatformDeps
	)
	if(MSVC)
		set_property(TARGET CemuRollbackSev0RegressionTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuRollbackSev0Regression COMMAND CemuRollbackSev0RegressionTest)
	set_tests_properties(CemuRollbackSev0Regression PROPERTIES ENVIRONMENT "FORGLORY_LOOPBACK_BIND=1")

	add_executable(CemuWaitingRoomRestoreRegressionTest
		tests/waiting_room_restore_regression_test.cpp
	)
	target_compile_definitions(CemuWaitingRoomRestoreRegressionTest PRIVATE
		ENABLE_4GLORY_PLUGIN=1
		CEMU_REPO_ROOT_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
	)
	target_include_directories(CemuWaitingRoomRestoreRegressionTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
		${CMAKE_CURRENT_SOURCE_DIR}/dependencies/brawlonline
	)
	target_link_libraries(CemuWaitingRoomRestoreRegressionTest PRIVATE
		smash4_online::all
	)
	if(MSVC)
		set_property(TARGET CemuWaitingRoomRestoreRegressionTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuWaitingRoomRestoreRegression COMMAND CemuWaitingRoomRestoreRegressionTest)

	add_executable(CemuPerfHitchTelemetryTest
		tests/perf_hitch_telemetry_test.cpp
		$<TARGET_OBJECTS:CemuTestCoreBackendObj>
	)
	target_compile_definitions(CemuPerfHitchTelemetryTest PRIVATE
		ENABLE_4GLORY_PLUGIN=1
		CEMU_REPO_ROOT_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
	)
	target_include_directories(CemuPerfHitchTelemetryTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuPerfHitchTelemetryTest PRIVATE
		smash4_online::all
		wiiunet::rollback_core
		wiiunet::transport
		wiiunet::smash4_compat
		brawlonline::picojson
		brawlonline::monocypher
		CemuForGloryPlatformDeps
	)
	if(MSVC)
		set_property(TARGET CemuPerfHitchTelemetryTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuPerfHitchTelemetry COMMAND CemuPerfHitchTelemetryTest)
	set_tests_properties(CemuPerfHitchTelemetry PROPERTIES ENVIRONMENT "FORGLORY_LOOPBACK_BIND=1")

	add_executable(CemuMidMatchDiskStallTest
		tests/midmatch_disk_stall_test.cpp
		$<TARGET_OBJECTS:CemuTestCoreBackendObj>
	)
	target_compile_definitions(CemuMidMatchDiskStallTest PRIVATE
		ENABLE_4GLORY_PLUGIN=1
	)
	target_include_directories(CemuMidMatchDiskStallTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuMidMatchDiskStallTest PRIVATE
		smash4_online::all
		wiiunet::rollback_core
		wiiunet::transport
		wiiunet::smash4_compat
		brawlonline::picojson
		brawlonline::monocypher
		CemuForGloryPlatformDeps
	)
	if(MSVC)
		set_property(TARGET CemuMidMatchDiskStallTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuMidMatchDiskStall COMMAND CemuMidMatchDiskStallTest)
	set_tests_properties(CemuMidMatchDiskStall PROPERTIES ENVIRONMENT "FORGLORY_LOOPBACK_BIND=1")

	add_executable(CemuSubframeW1ParityTest
		tests/subframe_w1_parity_test.cpp
		$<TARGET_OBJECTS:CemuTestCoreBackendObj>
	)
	target_compile_definitions(CemuSubframeW1ParityTest PRIVATE ENABLE_4GLORY_PLUGIN=1)
	target_include_directories(CemuSubframeW1ParityTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuSubframeW1ParityTest PRIVATE
		smash4_online::all
		wiiunet::rollback_core
		wiiunet::transport
		wiiunet::smash4_compat
		brawlonline::picojson
		brawlonline::monocypher
		CemuForGloryPlatformDeps
	)
	if(MSVC)
		set_property(TARGET CemuSubframeW1ParityTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuSubframeW1Parity COMMAND CemuSubframeW1ParityTest)
	set_tests_properties(CemuSubframeW1Parity PROPERTIES ENVIRONMENT "FORGLORY_LOOPBACK_BIND=1")

	add_executable(CemuWmCloseShutdownRegressionTest
		tests/wmclose_shutdown_regression_test.cpp
		$<TARGET_OBJECTS:CemuTestCoreBackendObj>
	)
	target_compile_definitions(CemuWmCloseShutdownRegressionTest PRIVATE
		ENABLE_4GLORY_PLUGIN=1
		CEMU_REPO_ROOT_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
	)
	target_include_directories(CemuWmCloseShutdownRegressionTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuWmCloseShutdownRegressionTest PRIVATE
		smash4_online::all
		wiiunet::rollback_core
		wiiunet::transport
		wiiunet::smash4_compat
		brawlonline::picojson
		brawlonline::monocypher
		CemuForGloryPlatformDeps
	)
	if(MSVC)
		set_property(TARGET CemuWmCloseShutdownRegressionTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuWmCloseShutdownRegression COMMAND CemuWmCloseShutdownRegressionTest)
	set_tests_properties(CemuWmCloseShutdownRegression PROPERTIES ENVIRONMENT "FORGLORY_LOOPBACK_BIND=1")

	add_executable(CemuRankedActiveSidecarTest
		tests/ranked_active_sidecar_test.cpp
		$<TARGET_OBJECTS:CemuTestCoreBackendObj>
	)
	target_compile_definitions(CemuRankedActiveSidecarTest PRIVATE
		ENABLE_4GLORY_PLUGIN=1
	)
	target_include_directories(CemuRankedActiveSidecarTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuRankedActiveSidecarTest PRIVATE
		smash4_online::all
		wiiunet::rollback_core
		wiiunet::transport
		wiiunet::smash4_compat
		brawlonline::picojson
		brawlonline::monocypher
		CemuForGloryPlatformDeps
	)
	if(MSVC)
		set_property(TARGET CemuRankedActiveSidecarTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuRankedActiveSidecar COMMAND CemuRankedActiveSidecarTest)
	set_tests_properties(CemuRankedActiveSidecar PROPERTIES ENVIRONMENT "FORGLORY_LOOPBACK_BIND=1")

	add_executable(CemuPublicCasualGameReportTest
		tests/public_casual_game_report_test.cpp
		$<TARGET_OBJECTS:CemuTestCoreBackendObj>
	)
	target_compile_definitions(CemuPublicCasualGameReportTest PRIVATE
		ENABLE_4GLORY_PLUGIN=1
		CEMU_REPO_ROOT_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
	)
	target_include_directories(CemuPublicCasualGameReportTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuPublicCasualGameReportTest PRIVATE
		smash4_online::all
		wiiunet::rollback_core
		wiiunet::transport
		wiiunet::smash4_compat
		brawlonline::picojson
		brawlonline::monocypher
		CemuForGloryPlatformDeps
	)
	if(MSVC)
		set_property(TARGET CemuPublicCasualGameReportTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuPublicCasualGameReport COMMAND CemuPublicCasualGameReportTest)
	set_tests_properties(CemuPublicCasualGameReport PROPERTIES ENVIRONMENT "FORGLORY_LOOPBACK_BIND=1")

	add_executable(CemuEarlyShutdownAndSettingsRegressionTest
		tests/early_shutdown_and_settings_regression_test.cpp
	)
	target_compile_definitions(CemuEarlyShutdownAndSettingsRegressionTest PRIVATE
		CEMU_REPO_ROOT_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
	)
	target_include_directories(CemuEarlyShutdownAndSettingsRegressionTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	if(MSVC)
		set_property(TARGET CemuEarlyShutdownAndSettingsRegressionTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuEarlyShutdownAndSettingsRegression COMMAND CemuEarlyShutdownAndSettingsRegressionTest)

	add_executable(CemuRendererGammaAndStageFlagsTest
		tests/renderer_gamma_and_stage_flags_test.cpp
		src/Cafe/Online/OnlinePlugin.cpp
		src/util/tinyxml2/tinyxml2.cpp
	)
	target_compile_definitions(CemuRendererGammaAndStageFlagsTest PRIVATE
		CEMU_REPO_ROOT_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
		CEMU_ONLINE_PLUGIN_NO_BUILTINS=1
	)
	target_include_directories(CemuRendererGammaAndStageFlagsTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	if(MSVC)
		set_property(TARGET CemuRendererGammaAndStageFlagsTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuRendererGammaAndStageFlags COMMAND CemuRendererGammaAndStageFlagsTest)

	add_executable(CemuSpectateProtocolAndClientTest
		tests/spectate_protocol_and_client_test.cpp
		src/Cafe/Online/Smash4/Smash4Spectate.cpp
		src/Cafe/Online/Smash4/Smash4SpectateOverlay.cpp
		$<TARGET_OBJECTS:CemuTestCoreBackendObj>
	)
	target_compile_definitions(CemuSpectateProtocolAndClientTest PRIVATE
		ENABLE_4GLORY_PLUGIN=1
		CEMU_SPECTATE_HEADLESS_TEST=1
	)
	target_include_directories(CemuSpectateProtocolAndClientTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuSpectateProtocolAndClientTest PRIVATE
		smash4_online::all
		wiiunet::rollback_core
		wiiunet::transport
		wiiunet::smash4_compat
		brawlonline::picojson
		brawlonline::monocypher
		CemuForGloryPlatformDeps
	)
	if(MSVC)
		set_property(TARGET CemuSpectateProtocolAndClientTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuSpectateProtocolAndClient COMMAND CemuSpectateProtocolAndClientTest)
	set_tests_properties(CemuSpectateProtocolAndClient PROPERTIES ENVIRONMENT "FORGLORY_LOOPBACK_BIND=1")

	add_executable(CemuRoomRotationAndBenchTest
		tests/room_rotation_and_bench_test.cpp
		$<TARGET_OBJECTS:CemuTestCoreBackendObj>
	)
	target_compile_definitions(CemuRoomRotationAndBenchTest PRIVATE
		ENABLE_4GLORY_PLUGIN=1
	)
	target_include_directories(CemuRoomRotationAndBenchTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuRoomRotationAndBenchTest PRIVATE
		smash4_online::all
		wiiunet::rollback_core
		wiiunet::transport
		wiiunet::smash4_compat
		brawlonline::picojson
		brawlonline::monocypher
		CemuForGloryPlatformDeps
	)
	if(MSVC)
		set_property(TARGET CemuRoomRotationAndBenchTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuRoomRotationAndBench COMMAND CemuRoomRotationAndBenchTest)
	set_tests_properties(CemuRoomRotationAndBench PROPERTIES ENVIRONMENT "FORGLORY_LOOPBACK_BIND=1")

	add_executable(CemuRoomCasualAndResultsTest
		tests/room_casual_and_results_test.cpp
	)
	target_compile_definitions(CemuRoomCasualAndResultsTest PRIVATE ENABLE_4GLORY_PLUGIN=1)
	target_include_directories(CemuRoomCasualAndResultsTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuRoomCasualAndResultsTest PRIVATE
		smash4_online::core
		wiiunet::smash4_compat
	)
	if(MSVC)
		set_property(TARGET CemuRoomCasualAndResultsTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuRoomCasualAndResults COMMAND CemuRoomCasualAndResultsTest)

	add_executable(CemuVctrlAndControlsRegressionTest
		tests/vctrl_and_controls_regression_test.cpp
	)
	target_compile_definitions(CemuVctrlAndControlsRegressionTest PRIVATE
		ENABLE_4GLORY_PLUGIN=1
		CEMU_REPO_ROOT_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
	)
	target_include_directories(CemuVctrlAndControlsRegressionTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuVctrlAndControlsRegressionTest PRIVATE
		smash4_online::core
		wiiunet::smash4_compat
	)
	if(MSVC)
		set_property(TARGET CemuVctrlAndControlsRegressionTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuVctrlAndControlsRegression COMMAND CemuVctrlAndControlsRegressionTest)

	add_executable(CemuZeroBleedAnd4xmRegressionTest
		tests/zerobleed_and_4xm_regression_test.cpp
	)
	target_compile_definitions(CemuZeroBleedAnd4xmRegressionTest PRIVATE
		ENABLE_4GLORY_PLUGIN=1
		CEMU_REPO_ROOT_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
	)
	target_include_directories(CemuZeroBleedAnd4xmRegressionTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuZeroBleedAnd4xmRegressionTest PRIVATE
		smash4_online::core
		${CMAKE_DL_LIBS}
	)
	if(MSVC)
		set_property(TARGET CemuZeroBleedAnd4xmRegressionTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuZeroBleedAnd4xmRegression COMMAND CemuZeroBleedAnd4xmRegressionTest)

	add_executable(CemuOfflineZeroInterferenceAuditTest
		tests/offline_zero_interference_audit_test.cpp
	)
	target_compile_definitions(CemuOfflineZeroInterferenceAuditTest PRIVATE ENABLE_4GLORY_PLUGIN=1)
	target_include_directories(CemuOfflineZeroInterferenceAuditTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuOfflineZeroInterferenceAuditTest PRIVATE
		smash4_online::all
	)
	if(MSVC)
		set_property(TARGET CemuOfflineZeroInterferenceAuditTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuOfflineZeroInterferenceAudit COMMAND CemuOfflineZeroInterferenceAuditTest)

	add_executable(CemuNativeTagMultiportTest
		tests/native_tag_multiport_test.cpp
		src/Cafe/Online/Smash4/Smash4Persistence.cpp
	)
	target_compile_definitions(CemuNativeTagMultiportTest PRIVATE ENABLE_4GLORY_PLUGIN=1)
	target_include_directories(CemuNativeTagMultiportTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuNativeTagMultiportTest PRIVATE
		smash4_online::core
		wiiunet::smash4_compat
		brawlonline::picojson
	)
	if(MSVC)
		set_property(TARGET CemuNativeTagMultiportTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuNativeTagMultiport COMMAND CemuNativeTagMultiportTest)

	add_executable(CemuRoomCodeUiTest
		tests/room_code_ui_test.cpp
		src/Cafe/Online/Smash4/Smash4Persistence.cpp
	)
	target_compile_definitions(CemuRoomCodeUiTest PRIVATE ENABLE_4GLORY_PLUGIN=1)
	target_include_directories(CemuRoomCodeUiTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuRoomCodeUiTest PRIVATE
		smash4_online::core
		wiiunet::smash4_compat
		brawlonline::picojson
	)
	if(MSVC)
		set_property(TARGET CemuRoomCodeUiTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuRoomCodeUi COMMAND CemuRoomCodeUiTest)

	add_executable(CemuClipRenderPipelineTest
		tests/clip_render_pipeline_test.cpp
	)
	target_compile_definitions(CemuClipRenderPipelineTest PRIVATE
		ENABLE_4GLORY_PLUGIN=1
		CEMU_REPO_ROOT_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
	)
	target_include_directories(CemuClipRenderPipelineTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuClipRenderPipelineTest PRIVATE
		smash4_online::core
	)
	if(MSVC)
		set_property(TARGET CemuClipRenderPipelineTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuClipRenderPipeline COMMAND CemuClipRenderPipelineTest)
endif()

if(CEMU_BUILD_TESTS)
	add_executable(CemuAudioLatencyTest
		tests/audio_latency_test.cpp
	)
	target_include_directories(CemuAudioLatencyTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	if(MSVC)
		set_property(TARGET CemuAudioLatencyTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuAudioLatency COMMAND CemuAudioLatencyTest)

	add_executable(CemuCubebStreamLifecycleTest
		tests/cubeb_stream_lifecycle_test.cpp
	)
	target_compile_definitions(CemuCubebStreamLifecycleTest PRIVATE
		CEMU_REPO_ROOT_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
	)
	target_include_directories(CemuCubebStreamLifecycleTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	if(MSVC)
		set_property(TARGET CemuCubebStreamLifecycleTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuCubebStreamLifecycle COMMAND CemuCubebStreamLifecycleTest)

	if(TARGET CemuTestCoreBackendObj)
		add_executable(CemuBackgroundAudioTest
			tests/background_audio_test.cpp
			$<TARGET_OBJECTS:CemuTestCoreBackendObj>
		)
		target_compile_definitions(CemuBackgroundAudioTest PRIVATE
			ENABLE_4GLORY_PLUGIN=1
			CEMU_REPO_ROOT_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
		)
		target_include_directories(CemuBackgroundAudioTest PRIVATE
			${CMAKE_CURRENT_SOURCE_DIR}/src
		)
		target_link_libraries(CemuBackgroundAudioTest PRIVATE
			smash4_online::all
			wiiunet::rollback_core
			wiiunet::transport
			wiiunet::smash4_compat
			brawlonline::picojson
			brawlonline::monocypher
			CemuForGloryPlatformDeps
		)
		if(MSVC)
			set_property(TARGET CemuBackgroundAudioTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
		endif()
		add_test(NAME CemuBackgroundAudio COMMAND CemuBackgroundAudioTest)
		set_tests_properties(CemuBackgroundAudio PROPERTIES ENVIRONMENT "FORGLORY_LOOPBACK_BIND=1")
	endif()

	add_executable(CemuRollbackIpcQuiesceTest
		tests/rollback_ipc_quiesce_test.cpp
	)
	target_include_directories(CemuRollbackIpcQuiesceTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	if(MSVC)
		set_property(TARGET CemuRollbackIpcQuiesceTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuRollbackIpcQuiesce COMMAND CemuRollbackIpcQuiesceTest)
endif()

if(CEMU_BUILD_TESTS AND ENABLE_VULKAN)
	add_executable(CemuVulkanFormatFeaturesTest
		tests/vulkan_format_features_test.cpp
	)
	target_include_directories(CemuVulkanFormatFeaturesTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
		${CMAKE_CURRENT_SOURCE_DIR}/dependencies/Vulkan-Headers/include
	)
	if(MSVC)
		set_property(TARGET CemuVulkanFormatFeaturesTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuVulkanFormatFeatures COMMAND CemuVulkanFormatFeaturesTest)

	add_executable(CemuVulkanGpuSelectionPolicyTest
		tests/vulkan_gpu_selection_policy_test.cpp
	)
	target_include_directories(CemuVulkanGpuSelectionPolicyTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
		${CMAKE_CURRENT_SOURCE_DIR}/dependencies/Vulkan-Headers/include
	)
	if(MSVC)
		set_property(TARGET CemuVulkanGpuSelectionPolicyTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuVulkanGpuSelectionPolicy COMMAND CemuVulkanGpuSelectionPolicyTest)

	add_executable(CemuVulkanGplStateKeyTest
		tests/vulkan_gpl_state_key_test.cpp
	)
	target_include_directories(CemuVulkanGplStateKeyTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
		${CMAKE_CURRENT_SOURCE_DIR}/dependencies/Vulkan-Headers/include
	)
	if(MSVC)
		set_property(TARGET CemuVulkanGplStateKeyTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuVulkanGplStateKey COMMAND CemuVulkanGplStateKeyTest)

	add_executable(CemuVulkanDeviceConfigTest
		tests/vulkan_device_config_test.cpp
	)
	target_include_directories(CemuVulkanDeviceConfigTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
		${CMAKE_CURRENT_SOURCE_DIR}/dependencies/Vulkan-Headers/include
	)
	if(MSVC)
		set_property(TARGET CemuVulkanDeviceConfigTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuVulkanDeviceConfig COMMAND CemuVulkanDeviceConfigTest)

	add_executable(CemuVulkanShaderProbePolicyTest
		tests/vulkan_shader_probe_policy_test.cpp
	)
	target_include_directories(CemuVulkanShaderProbePolicyTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
		${CMAKE_CURRENT_SOURCE_DIR}/dependencies/Vulkan-Headers/include
	)
	target_link_libraries(CemuVulkanShaderProbePolicyTest PRIVATE
		brawlonline::picojson
	)
	if(MSVC)
		set_property(TARGET CemuVulkanShaderProbePolicyTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuVulkanShaderProbePolicy COMMAND CemuVulkanShaderProbePolicyTest)

	add_executable(CemuVkrUploadBufferFallbackTest
		tests/vkr_upload_buffer_fallback_test.cpp
	)
	target_include_directories(CemuVkrUploadBufferFallbackTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	if(MSVC)
		set_property(TARGET CemuVkrUploadBufferFallbackTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuVkrUploadBufferFallback COMMAND CemuVkrUploadBufferFallbackTest)

	add_executable(CemuVkrBackbufferBlitDescriptorCacheTest
		tests/vkr_backbuffer_blit_descriptor_cache_test.cpp
	)
	target_include_directories(CemuVkrBackbufferBlitDescriptorCacheTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	if(MSVC)
		set_property(TARGET CemuVkrBackbufferBlitDescriptorCacheTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuVkrBackbufferBlitDescriptorCache COMMAND CemuVkrBackbufferBlitDescriptorCacheTest)

	add_executable(CemuVkrDeferredImguiDeleteTest
		tests/vkr_deferred_imgui_delete_test.cpp
	)
	target_include_directories(CemuVkrDeferredImguiDeleteTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	if(MSVC)
		set_property(TARGET CemuVkrDeferredImguiDeleteTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuVkrDeferredImguiDelete COMMAND CemuVkrDeferredImguiDeleteTest)

	add_executable(CemuVulkanPipelineCachePolicyTest
		tests/vulkan_pipeline_cache_policy_test.cpp
	)
	target_compile_definitions(CemuVulkanPipelineCachePolicyTest PRIVATE
		CEMU_REPO_ROOT_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
	)
	target_include_directories(CemuVulkanPipelineCachePolicyTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
		${CMAKE_CURRENT_SOURCE_DIR}/dependencies/Vulkan-Headers/include
	)
	if(MSVC)
		set_property(TARGET CemuVulkanPipelineCachePolicyTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuVulkanPipelineCachePolicy COMMAND CemuVulkanPipelineCachePolicyTest)

	add_executable(CemuVulkanViewportDepthRangeTest
		tests/vulkan_viewport_depth_range_test.cpp
	)
	target_compile_definitions(CemuVulkanViewportDepthRangeTest PRIVATE
		CEMU_REPO_ROOT_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
	)
	target_include_directories(CemuVulkanViewportDepthRangeTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	if(MSVC)
		set_property(TARGET CemuVulkanViewportDepthRangeTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuVulkanViewportDepthRange COMMAND CemuVulkanViewportDepthRangeTest)

	add_executable(CemuVulkanSwapchainAndTeardownTest
		tests/vulkan_swapchain_and_teardown_test.cpp
	)
	target_compile_definitions(CemuVulkanSwapchainAndTeardownTest PRIVATE
		CEMU_REPO_ROOT_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
	)
	target_include_directories(CemuVulkanSwapchainAndTeardownTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
		${CMAKE_CURRENT_SOURCE_DIR}/dependencies/Vulkan-Headers/include
	)
	if(MSVC)
		set_property(TARGET CemuVulkanSwapchainAndTeardownTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuVulkanSwapchainAndTeardown COMMAND CemuVulkanSwapchainAndTeardownTest)

	add_executable(CemuVulkanNullTextureSpecTest
		tests/vulkan_null_texture_spec_test.cpp
	)
	target_compile_definitions(CemuVulkanNullTextureSpecTest PRIVATE
		CEMU_REPO_ROOT_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
	)
	target_include_directories(CemuVulkanNullTextureSpecTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
		${CMAKE_CURRENT_SOURCE_DIR}/dependencies/Vulkan-Headers/include
	)
	if(MSVC)
		set_property(TARGET CemuVulkanNullTextureSpecTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuVulkanNullTextureSpec COMMAND CemuVulkanNullTextureSpecTest)
endif()

if(CEMU_BUILD_TESTS AND WIN32)
	add_executable(CemuWin32LongPathTest
		tests/win32_long_path_test.cpp
	)
	target_include_directories(CemuWin32LongPathTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	if(MSVC)
		set_property(TARGET CemuWin32LongPathTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuWin32LongPath COMMAND CemuWin32LongPathTest)

	add_executable(CemuWin32ExceptionHandlerTest
		tests/win32_exception_handler_test.cpp
	)
	target_compile_definitions(CemuWin32ExceptionHandlerTest PRIVATE
		CEMU_REPO_ROOT_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
	)
	target_include_directories(CemuWin32ExceptionHandlerTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	if(MSVC)
		set_property(TARGET CemuWin32ExceptionHandlerTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuWin32ExceptionHandler COMMAND CemuWin32ExceptionHandlerTest)
endif()

add_subdirectory(src)

if(CEMU_BUILD_TESTS)
	add_subdirectory(tests/shader_harness)

	add_executable(CemuRplUnloadEarlyShutdownTest
		tests/rpl_unload_early_shutdown_test.cpp
		src/Cafe/OS/RPL/rpl.cpp
		src/Cafe/OS/libs/coreinit/coreinit_Alarm.cpp
		src/util/crypto/crc32.cpp
	)
	if(MSVC)
		set_property(TARGET CemuRplUnloadEarlyShutdownTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	target_precompile_headers(CemuRplUnloadEarlyShutdownTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/Common/precompiled.h")
	target_include_directories(CemuRplUnloadEarlyShutdownTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuRplUnloadEarlyShutdownTest PRIVATE
		CemuCommon
		ZLIB::ZLIB
	)
	add_test(NAME CemuRplUnloadEarlyShutdown COMMAND CemuRplUnloadEarlyShutdownTest)

	add_executable(CemuH264NonVclDecodeTest
		tests/h264_non_vcl_decode_test.cpp
		src/Cafe/OS/libs/h264_avc/H264DecBackendAVC.cpp
		src/util/highresolutiontimer/HighResolutionTimer.cpp
	)
	if(MSVC)
		set_property(TARGET CemuH264NonVclDecodeTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	target_precompile_headers(CemuH264NonVclDecodeTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/Common/precompiled.h")
	target_include_directories(CemuH264NonVclDecodeTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuH264NonVclDecodeTest PRIVATE
		CemuCommon
		ih264d
	)
	add_test(NAME CemuH264NonVclDecode COMMAND CemuH264NonVclDecodeTest)
endif()

if(CEMU_BUILD_TESTS AND ENABLE_4GLORY_PLUGIN)
	add_executable(CemuMappedControllerSamplingTest
		tests/mapped_controller_sampling_test.cpp
		src/input/api/Controller.cpp
		src/input/api/ControllerState.cpp
		src/input/emulated/EmulatedController.cpp
		src/input/emulated/WPADController.cpp
		src/input/emulated/ProController.cpp
		src/input/emulated/ClassicController.cpp
		src/input/emulated/WiimoteController.cpp
		src/input/emulated/VPADController.cpp
	)
	target_compile_definitions(CemuMappedControllerSamplingTest PRIVATE ENABLE_4GLORY_PLUGIN=1)
	if(MSVC)
		target_compile_options(CemuMappedControllerSamplingTest PRIVATE /UHAS_SDL /UHAS_WIIMOTE)
		set_property(TARGET CemuMappedControllerSamplingTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	else()
		target_compile_options(CemuMappedControllerSamplingTest PRIVATE -UHAS_SDL -UHAS_WIIMOTE)
	endif()
	target_precompile_headers(CemuMappedControllerSamplingTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/Common/precompiled.h")
	target_include_directories(CemuMappedControllerSamplingTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
		${CMAKE_CURRENT_SOURCE_DIR}/src/gui/interface
		${CMAKE_CURRENT_SOURCE_DIR}/src/input
	)
	target_link_libraries(CemuMappedControllerSamplingTest PRIVATE
		CemuCommon
		smash4_online::core
		wiiunet::smash4_compat
		glm::glm
		pugixml::pugixml
	)
	add_test(NAME CemuMappedControllerSampling COMMAND CemuMappedControllerSamplingTest)

	add_executable(CemuInputControllerRemovalTest
		tests/input_controller_removal_test.cpp
		src/input/api/Controller.cpp
		src/input/api/ControllerState.cpp
		src/input/emulated/EmulatedController.cpp
		src/input/emulated/WPADController.cpp
		src/input/emulated/ProController.cpp
		src/input/emulated/ClassicController.cpp
		src/input/emulated/WiimoteController.cpp
		src/input/emulated/VPADController.cpp
	)
	target_compile_definitions(CemuInputControllerRemovalTest PRIVATE ENABLE_4GLORY_PLUGIN=1)
	if(MSVC)
		target_compile_options(CemuInputControllerRemovalTest PRIVATE /UHAS_SDL /UHAS_WIIMOTE)
		set_property(TARGET CemuInputControllerRemovalTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	else()
		target_compile_options(CemuInputControllerRemovalTest PRIVATE -UHAS_SDL -UHAS_WIIMOTE)
	endif()
	target_precompile_headers(CemuInputControllerRemovalTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/Common/precompiled.h")
	target_include_directories(CemuInputControllerRemovalTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
		${CMAKE_CURRENT_SOURCE_DIR}/src/gui/interface
		${CMAKE_CURRENT_SOURCE_DIR}/src/input
	)
	target_link_libraries(CemuInputControllerRemovalTest PRIVATE
		CemuCommon
		glm::glm
		pugixml::pugixml
	)
	add_test(NAME CemuInputControllerRemoval COMMAND CemuInputControllerRemovalTest)

	add_executable(CemuInputAsyncDeviceRescanTest
		tests/input_async_device_rescan_test.cpp
		src/input/InputManager.cpp
		src/input/api/Controller.cpp
		src/input/api/ControllerState.cpp
		src/input/emulated/EmulatedController.cpp
		src/input/emulated/WPADController.cpp
		src/input/emulated/ProController.cpp
		src/input/emulated/ClassicController.cpp
		src/input/emulated/WiimoteController.cpp
		src/input/emulated/VPADController.cpp
	)
	target_compile_definitions(CemuInputAsyncDeviceRescanTest PRIVATE
		ENABLE_4GLORY_PLUGIN=1
		CEMU_REPO_ROOT_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
		HAS_KEYBOARD=0
		HAS_XINPUT=0
		HAS_DSU=0
	)
	if(MSVC)
		target_compile_options(CemuInputAsyncDeviceRescanTest PRIVATE
			/UHAS_SDL /UHAS_WIIMOTE /UHAS_GAMECUBE /UHAS_LIBUSB /UHAS_DIRECTINPUT /DHAS_DIRECTINPUT=0)
		set_property(TARGET CemuInputAsyncDeviceRescanTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	else()
		target_compile_options(CemuInputAsyncDeviceRescanTest PRIVATE
			-UHAS_SDL -UHAS_WIIMOTE -UHAS_GAMECUBE -UHAS_LIBUSB -UHAS_DIRECTINPUT)
	endif()
	target_precompile_headers(CemuInputAsyncDeviceRescanTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/Common/precompiled.h")
	target_include_directories(CemuInputAsyncDeviceRescanTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
		${CMAKE_CURRENT_SOURCE_DIR}/src/gui/interface
		${CMAKE_CURRENT_SOURCE_DIR}/src/input
	)
	target_link_libraries(CemuInputAsyncDeviceRescanTest PRIVATE
		CemuCommon
		glm::glm
		pugixml::pugixml
	)
	add_test(NAME CemuInputAsyncDeviceRescan COMMAND CemuInputAsyncDeviceRescanTest)

	add_executable(CemuTitleListMandatoryScanTest
		tests/titlelist_mandatory_scan_test.cpp
		src/Cafe/TitleList/TitleList.cpp
	)
	if(MSVC)
		set_property(TARGET CemuTitleListMandatoryScanTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	target_precompile_headers(CemuTitleListMandatoryScanTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/Common/precompiled.h")
	target_include_directories(CemuTitleListMandatoryScanTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuTitleListMandatoryScanTest PRIVATE
		CemuCommon
		pugixml::pugixml
		ZArchive::zarchive
	)
	add_test(NAME CemuTitleListMandatoryScan COMMAND CemuTitleListMandatoryScanTest)

	add_executable(CemuReplayKeyframeOomTest
		tests/replay_keyframe_oom_test.cpp
	)
	if(MSVC)
		set_property(TARGET CemuReplayKeyframeOomTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	target_include_directories(CemuReplayKeyframeOomTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuReplayKeyframeOomTest PRIVATE
		zstd::zstd
	)
	add_test(NAME CemuReplayKeyframeOom COMMAND CemuReplayKeyframeOomTest)

	add_executable(CemuReplaySeekFreezeRegressionTest
		tests/replay_seek_freeze_regression_test.cpp
	)
	if(MSVC)
		set_property(TARGET CemuReplaySeekFreezeRegressionTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	target_compile_definitions(CemuReplaySeekFreezeRegressionTest PRIVATE
		CEMU_REPO_ROOT_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
	)
	target_include_directories(CemuReplaySeekFreezeRegressionTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuReplaySeekFreezeRegressionTest PRIVATE
		zstd::zstd
	)
	add_test(NAME CemuReplaySeekFreezeRegression COMMAND CemuReplaySeekFreezeRegressionTest)

	if(TARGET CemuTestCoreBackendObj)
		add_executable(CemuInputPacingUxTest
			tests/input_pacing_ux_test.cpp
			$<TARGET_OBJECTS:CemuTestCoreBackendObj>
		)
		target_compile_definitions(CemuInputPacingUxTest PRIVATE ENABLE_4GLORY_PLUGIN=1)
		target_include_directories(CemuInputPacingUxTest PRIVATE
			${CMAKE_CURRENT_SOURCE_DIR}/src
		)
		target_link_libraries(CemuInputPacingUxTest PRIVATE
			smash4_online::all
			wiiunet::rollback_core
			wiiunet::transport
			wiiunet::smash4_compat
			brawlonline::picojson
			brawlonline::monocypher
			CemuForGloryPlatformDeps
		)
		if(MSVC)
			set_property(TARGET CemuInputPacingUxTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
		endif()
		add_test(NAME CemuInputPacingUx COMMAND CemuInputPacingUxTest)
		set_tests_properties(CemuInputPacingUx PROPERTIES ENVIRONMENT "FORGLORY_LOOPBACK_BIND=1")
	endif()

	add_executable(CemuLiveTriageAndCorpusBugsTest
		tests/live_triage_and_corpus_bugs_test.cpp
	)
	target_compile_definitions(CemuLiveTriageAndCorpusBugsTest PRIVATE
		ENABLE_4GLORY_PLUGIN=1
		CEMU_REPO_ROOT_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
	)
	target_include_directories(CemuLiveTriageAndCorpusBugsTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuLiveTriageAndCorpusBugsTest PRIVATE
		smash4_online::core
	)
	if(WIN32)
		target_link_libraries(CemuLiveTriageAndCorpusBugsTest PRIVATE ole32)
	endif()
	if(MSVC)
		set_property(TARGET CemuLiveTriageAndCorpusBugsTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	add_test(NAME CemuLiveTriageAndCorpusBugs COMMAND CemuLiveTriageAndCorpusBugsTest)
endif()

if(CEMU_BUILD_TESTS AND ENABLE_SDL)
	add_executable(CemuSDLGuidMatchTest
		tests/sdl_guid_match_test.cpp
	)
	if(MSVC)
		set_property(TARGET CemuSDLGuidMatchTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	target_include_directories(CemuSDLGuidMatchTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuSDLGuidMatchTest PRIVATE
		SDL3::Headers
	)
	add_test(NAME CemuSDLGuidMatch COMMAND CemuSDLGuidMatchTest)
endif()

if(CEMU_BUILD_TESTS)
	add_executable(CemuGcUsbIsolationPolicyTest
		tests/gc_usb_isolation_policy_test.cpp
	)
	if(MSVC)
		set_property(TARGET CemuGcUsbIsolationPolicyTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	target_include_directories(CemuGcUsbIsolationPolicyTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	add_test(NAME CemuGcUsbIsolationPolicy COMMAND CemuGcUsbIsolationPolicyTest)

	add_executable(CemuWuaCliConverterTest
		tests/wua_cli_converter_test.cpp
	)
	if(MSVC)
		set_property(TARGET CemuWuaCliConverterTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	target_include_directories(CemuWuaCliConverterTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuWuaCliConverterTest PRIVATE
		ZArchive::zarchive
	)
	add_test(NAME CemuWuaCliConverter COMMAND CemuWuaCliConverterTest)

	add_executable(CemuFscWudLinkSkipTest
		tests/fsc_wud_link_skip_test.cpp
		src/Cafe/Filesystem/fsc.cpp
		src/Cafe/Filesystem/fscDeviceWud.cpp
	)
	if(MSVC)
		set_property(TARGET CemuFscWudLinkSkipTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	endif()
	target_precompile_headers(CemuFscWudLinkSkipTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/Common/precompiled.h")
	target_include_directories(CemuFscWudLinkSkipTest PRIVATE
		${CMAKE_CURRENT_SOURCE_DIR}/src
	)
	target_link_libraries(CemuFscWudLinkSkipTest PRIVATE
		CemuCommon
	)
	add_test(NAME CemuFscWudLinkSkip COMMAND CemuFscWudLinkSkipTest)
endif()
