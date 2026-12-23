# Generates git_hash.h at build time and updates it only when the commit SHA changes.
if(NOT DEFINED GIT_DIR OR NOT DEFINED OUT)
	message(FATAL_ERROR "UpdateGitHash.cmake requires -DGIT_DIR=<dir> and -DOUT=<path>")
endif()

execute_process(
	COMMAND git log --format=%h -1
	WORKING_DIRECTORY "${GIT_DIR}"
	RESULT_VARIABLE _git_res
	OUTPUT_VARIABLE _git_hash
	OUTPUT_STRIP_TRAILING_WHITESPACE
	ERROR_QUIET
)

if(NOT _git_res EQUAL 0 OR _git_hash STREQUAL "")
	set(_git_hash "unknown")
endif()

get_filename_component(_out_dir "${OUT}" DIRECTORY)
file(MAKE_DIRECTORY "${_out_dir}")

set(_tmp "${OUT}.tmp")
file(WRITE "${_tmp}" "#pragma once\n#define EMULATOR_HASH ${_git_hash}\n")
execute_process(COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${_tmp}" "${OUT}")
file(REMOVE "${_tmp}")
