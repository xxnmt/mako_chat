# Some Windows GUI test executables return success without a completed QtTest run.
# Require a fresh, finished report as well as a successful process.
file(WRITE "${REPORT}" "")
execute_process(COMMAND "${EXE}" -o "${REPORT},txt" RESULT_VARIABLE status)
file(STRINGS "${REPORT}" summary REGEX "^(Totals:|.*Finished testing of |FAIL!|QFATAL)")
message(STATUS "${summary}")
if(NOT status STREQUAL "0" OR NOT summary MATCHES "Totals: [1-9][0-9]* passed, 0 failed,"
   OR NOT summary MATCHES "Finished testing of " OR summary MATCHES "FAIL!|QFATAL")
    message(FATAL_ERROR "Incomplete or failed QtTest (exit ${status}). See ${REPORT}")
endif()
