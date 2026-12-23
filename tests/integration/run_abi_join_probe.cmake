if(NOT DEFINED WORKER OR NOT DEFINED LIBRARY OR NOT DEFINED PROBE_ROOT)
    message(FATAL_ERROR "WORKER, LIBRARY, and PROBE_ROOT are required")
endif()
if(NOT DEFINED HOST_PERMISSION)
    set(HOST_PERMISSION public)
endif()

file(REMOVE_RECURSE "${PROBE_ROOT}")
foreach(dir host-data joiner-data host-run joiner-run coord)
    file(MAKE_DIRECTORY "${PROBE_ROOT}/${dir}")
endforeach()

set(host_command ${WORKER} ${LIBRARY} host
    ${PROBE_ROOT}/host-data ${PROBE_ROOT}/host-run ${PROBE_ROOT}/coord Host ${HOST_PERMISSION})
set(joiner_command ${WORKER} ${LIBRARY} joiner
    ${PROBE_ROOT}/joiner-data ${PROBE_ROOT}/joiner-run ${PROBE_ROOT}/coord Joiner ${HOST_PERMISSION})
if(DEFINED EMULATOR AND NOT "${EMULATOR}" STREQUAL "")
    list(INSERT host_command 0 ${EMULATOR})
    list(INSERT joiner_command 0 ${EMULATOR})
endif()

# The two workers run concurrently and coordinate only through owned files under coord/, so their
# result files carry an exact failure reason without any shell or process-launcher.
execute_process(
    COMMAND ${host_command}
    COMMAND ${joiner_command}
    RESULTS_VARIABLE results
    ERROR_VARIABLE errors
    TIMEOUT 90
)
if(NOT "${results}" STREQUAL "0;0")
    set(details "${errors}")
    foreach(role host joiner)
        if(EXISTS "${PROBE_ROOT}/coord/${role}.result")
            file(READ "${PROBE_ROOT}/coord/${role}.result" result)
            string(APPEND details " ${role}=${result}")
        endif()
    endforeach()
    message(FATAL_ERROR "ABI join workers failed (${results}):${details}")
endif()

foreach(role host joiner)
    file(READ "${PROBE_ROOT}/coord/${role}.result" result)
    if(NOT result STREQUAL "ok")
        message(FATAL_ERROR "${role} result: ${result}")
    endif()
endforeach()
