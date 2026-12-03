set(revision "unknown")
set(worktree "unknown")
if(GIT_EXECUTABLE)
    execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse --verify HEAD
        WORKING_DIRECTORY "${SOURCE_DIR}"
        RESULT_VARIABLE result OUTPUT_VARIABLE head OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
    if(result EQUAL 0 AND head MATCHES "^[0-9a-f]+$")
        set(revision "${head}")
        execute_process(COMMAND "${GIT_EXECUTABLE}" --no-optional-locks status --porcelain
            WORKING_DIRECTORY "${SOURCE_DIR}"
            RESULT_VARIABLE status_result OUTPUT_VARIABLE status ERROR_QUIET)
        if(status_result EQUAL 0)
            if(status STREQUAL "")
                set(worktree "clean")
            else()
                set(worktree "dirty")
            endif()
        endif()
    endif()
endif()
file(CONFIGURE OUTPUT "${OUTPUT_PATH}" CONTENT [=[
#pragma once
#define MAKO_BUILD_GIT_SHA "@revision@"
#define MAKO_BUILD_WORKTREE "@worktree@"
]=] @ONLY)
