set(MB_GIT_COMMIT "unknown")
set(MB_DETECTED_VERSION "0.0.0")
if(GIT_EXECUTABLE AND EXISTS "${MB_SOURCE_DIR}/.git")
  execute_process(
    COMMAND "${GIT_EXECUTABLE}" rev-parse --verify HEAD
    WORKING_DIRECTORY "${MB_SOURCE_DIR}"
    OUTPUT_VARIABLE MB_REVISION
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
  )
  if(MB_REVISION MATCHES "^[0-9a-f]+$")
    set(MB_GIT_COMMIT "${MB_REVISION}")
    string(SUBSTRING "${MB_REVISION}" 0 12 MB_SHORT_REVISION)
    set(MB_DETECTED_VERSION "0.0.0-dev+g${MB_SHORT_REVISION}")
    execute_process(
      COMMAND "${GIT_EXECUTABLE}" describe --tags --match "v[0-9]*" --match "[0-9]*" HEAD
      WORKING_DIRECTORY "${MB_SOURCE_DIR}"
      OUTPUT_VARIABLE MB_DESCRIPTION
      OUTPUT_STRIP_TRAILING_WHITESPACE
      ERROR_QUIET
    )
    if(MB_DESCRIPTION MATCHES "^v?([0-9]+(\\.[0-9]+)?(\\.[0-9]+)?(\\.[0-9]+)?)$")
      set(MB_DETECTED_VERSION "${CMAKE_MATCH_1}")
    elseif(MB_DESCRIPTION MATCHES "^v?([0-9]+\\.[0-9]+\\.[0-9]+)-([0-9]+)-g[0-9a-f]+$")
      set(MB_DETECTED_VERSION "${CMAKE_MATCH_1}-dev.${CMAKE_MATCH_2}+g${MB_SHORT_REVISION}")
    endif()
  endif()
endif()

if(NOT MONOBLOK_GIT_COMMIT STREQUAL "")
  if(NOT MONOBLOK_GIT_COMMIT MATCHES "^[0-9a-f]+$")
    message(FATAL_ERROR "MONOBLOK_GIT_COMMIT must be a hexadecimal Git revision")
  endif()
  set(MB_GIT_COMMIT "${MONOBLOK_GIT_COMMIT}")
  if(MB_DETECTED_VERSION STREQUAL "0.0.0")
    string(SUBSTRING "${MB_GIT_COMMIT}" 0 12 MB_SHORT_REVISION)
    set(MB_DETECTED_VERSION "0.0.0-dev+g${MB_SHORT_REVISION}")
  endif()
endif()

if(MONOBLOK_VERSION STREQUAL "")
  set(MONOBLOK_VERSION "${MB_DETECTED_VERSION}")
endif()
if(NOT MONOBLOK_VERSION MATCHES "^[0-9][0-9A-Za-z.+-]*$")
  message(FATAL_ERROR "Invalid MONOBLOK_VERSION: ${MONOBLOK_VERSION}")
endif()
configure_file("${MB_SOURCE_DIR}/src/mb_version.h.in" "${MB_VERSION_HEADER}" @ONLY)
