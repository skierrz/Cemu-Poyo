add_executable(CemuShaderOldFE
	oldfe.cpp
)

set_target_properties(CemuShaderOldFE PROPERTIES
	OUTPUT_NAME "shader_oldfe"
)

target_include_directories(CemuShaderOldFE PRIVATE
	${CMAKE_SOURCE_DIR}/src
)

if(MSVC)
	set_property(TARGET CemuShaderOldFE PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	target_compile_definitions(CemuShaderOldFE PRIVATE WIN32_LEAN_AND_MEAN CURL_STATICLIB _CRT_SECURE_NO_WARNINGS)
elseif(UNIX)
	if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
		target_compile_options(CemuShaderOldFE PRIVATE -Wno-ambiguous-reversed-operator)
	endif()
	target_compile_options(CemuShaderOldFE PRIVATE
		-Wno-multichar
		-Wno-invalid-offsetof
		-Wno-switch
		-Wno-ignored-attributes
		-Wno-deprecated-enum-enum-conversion
	)
endif()

if(glslang_VERSION VERSION_LESS "15.0.0")
	set(_shader_harness_glslang_target "glslang::SPIRV")
else()
	set(_shader_harness_glslang_target "glslang::glslang")
endif()

target_link_libraries(CemuShaderOldFE PRIVATE
	CemuCafe
	CemuGui
	CemuAudio
	CemuInput
	CemuConfig
	CemuComponents
	CemuCommon
	CemuUtil
	${_shader_harness_glslang_target}
	glslang::glslang-default-resource-limits
)

if(ENABLE_SDL)
	target_link_libraries(CemuShaderOldFE PRIVATE SDL3::SDL3)
endif()

if(WIN32)
	target_link_libraries(CemuShaderOldFE PRIVATE dbghelp)
endif()

if(MSVC AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
	execute_process(COMMAND "${CMAKE_CXX_COMPILER}" /clang:--rtlib=compiler-rt /clang:-print-libgcc-file-name
		RESULT_VARIABLE _shader_harness_clang_rt_res
		OUTPUT_VARIABLE _shader_harness_clang_rt_lib
		OUTPUT_STRIP_TRAILING_WHITESPACE)
	if(_shader_harness_clang_rt_res EQUAL 0 AND EXISTS "${_shader_harness_clang_rt_lib}")
		target_link_libraries(CemuShaderOldFE PRIVATE "${_shader_harness_clang_rt_lib}")
	endif()
endif()

if(APPLE)
	target_link_libraries(CemuShaderOldFE PRIVATE
		"-framework CoreFoundation"
		"-framework Foundation"
		"-framework IOKit"
		objc
	)
endif()

if(UNIX AND NOT APPLE)
	target_link_options(CemuShaderOldFE PRIVATE -z noexecstack)
	target_link_options(CemuShaderOldFE PRIVATE "$<$<CONFIG:Release>:-Xlinker;--strip-debug>")
endif()

if(BSD)
	target_link_libraries(CemuShaderOldFE PRIVATE execinfo SPIRV-Tools SPIRV-Tools-opt)
endif()

if(ENABLE_VULKAN)
	find_library(SHADER_HARNESS_VULKAN_LIB NAMES vulkan vulkan-1)
	if(SHADER_HARNESS_VULKAN_LIB OR WIN32)
		add_executable(CemuShaderDrvBench
			drvbench.cpp
		)
		set_target_properties(CemuShaderDrvBench PROPERTIES
			OUTPUT_NAME "shader_drvbench"
		)
		target_include_directories(CemuShaderDrvBench BEFORE PRIVATE
			${CMAKE_SOURCE_DIR}/dependencies/Vulkan-Headers/include
		)
		if(MSVC)
			set_property(TARGET CemuShaderDrvBench PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
			target_compile_definitions(CemuShaderDrvBench PRIVATE _CRT_SECURE_NO_WARNINGS)
		endif()
		if(SHADER_HARNESS_VULKAN_LIB)
			target_link_libraries(CemuShaderDrvBench PRIVATE
				${SHADER_HARNESS_VULKAN_LIB}
				Threads::Threads
			)
		else()
			target_compile_definitions(CemuShaderDrvBench PRIVATE SHADER_HARNESS_DYNAMIC_VULKAN=1)
			target_link_libraries(CemuShaderDrvBench PRIVATE
				Threads::Threads
			)
		endif()

		add_executable(CemuShaderOracle
			oracle.cpp
		)
		set_target_properties(CemuShaderOracle PROPERTIES
			OUTPUT_NAME "shader_oracle"
		)
		target_include_directories(CemuShaderOracle BEFORE PRIVATE
			${CMAKE_SOURCE_DIR}/dependencies/Vulkan-Headers/include
		)
		if(MSVC)
			set_property(TARGET CemuShaderOracle PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
			target_compile_definitions(CemuShaderOracle PRIVATE _CRT_SECURE_NO_WARNINGS)
		endif()
		if(SHADER_HARNESS_VULKAN_LIB)
			target_link_libraries(CemuShaderOracle PRIVATE
				${SHADER_HARNESS_VULKAN_LIB}
				${_shader_harness_glslang_target}
				glslang::glslang-default-resource-limits
				Threads::Threads
			)
		else()
			target_compile_definitions(CemuShaderOracle PRIVATE SHADER_HARNESS_DYNAMIC_VULKAN=1)
			target_link_libraries(CemuShaderOracle PRIVATE
				${_shader_harness_glslang_target}
				glslang::glslang-default-resource-limits
				Threads::Threads
			)
		endif()
	else()
		message(WARNING "Vulkan loader library not found; skipping CemuShaderDrvBench")
	endif()

	add_executable(CemuVulkanGplSpirvFixesTest
		${CMAKE_SOURCE_DIR}/tests/vulkan_gpl_spirv_fixes_test.cpp
	)
	target_include_directories(CemuVulkanGplSpirvFixesTest PRIVATE
		${CMAKE_SOURCE_DIR}/src
		${CMAKE_SOURCE_DIR}/dependencies/Vulkan-Headers/include
	)
	if(MSVC)
		set_property(TARGET CemuVulkanGplSpirvFixesTest PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
		target_compile_definitions(CemuVulkanGplSpirvFixesTest PRIVATE WIN32_LEAN_AND_MEAN CURL_STATICLIB _CRT_SECURE_NO_WARNINGS)
	endif()
	target_link_libraries(CemuVulkanGplSpirvFixesTest PRIVATE
		CemuCafe
		CemuGui
		CemuAudio
		CemuInput
		CemuConfig
		CemuComponents
		CemuCommon
		CemuUtil
		${_shader_harness_glslang_target}
		glslang::glslang-default-resource-limits
	)
	if(ENABLE_SDL)
		target_link_libraries(CemuVulkanGplSpirvFixesTest PRIVATE SDL3::SDL3)
	endif()
	if(WIN32)
		target_link_libraries(CemuVulkanGplSpirvFixesTest PRIVATE dbghelp)
	endif()
	if(APPLE)
		target_link_libraries(CemuVulkanGplSpirvFixesTest PRIVATE
			"-framework CoreFoundation"
			"-framework Foundation"
			"-framework IOKit"
			objc
		)
	endif()
	if(UNIX AND NOT APPLE)
		target_link_options(CemuVulkanGplSpirvFixesTest PRIVATE -z noexecstack)
	endif()
	if(BSD)
		target_link_libraries(CemuVulkanGplSpirvFixesTest PRIVATE execinfo SPIRV-Tools SPIRV-Tools-opt)
	endif()
	if(MSVC AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND _shader_harness_clang_rt_res EQUAL 0 AND EXISTS "${_shader_harness_clang_rt_lib}")
		target_link_libraries(CemuVulkanGplSpirvFixesTest PRIVATE "${_shader_harness_clang_rt_lib}")
	endif()
	add_test(NAME CemuVulkanGplSpirvFixes COMMAND CemuVulkanGplSpirvFixesTest)
endif()
