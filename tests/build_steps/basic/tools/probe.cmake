# A step that shows how many steps run at the same time and in which order they end:
#   cmake -DNAME=<step> -DDIR=<folder> -DSLEEP=<seconds> [-DFAIL=1] [-DNEEDS=<file>] -P probe.cmake
# It marks itself as running in <DIR>/running, sleeps, counts the steps marked there, writes the count to <DIR>/<NAME>.seen and
# unmarks itself. At most `jobs` steps run at once, so no count can be larger than the limit. NEEDS: a file that must exist
# already (the step it runs after made it). FAIL: exit with status 1.
cmake_minimum_required(VERSION 3.20)
if(DEFINED NEEDS AND NOT EXISTS "${NEEDS}")
    message(FATAL_ERROR "probe ${NAME}: '${NEEDS}' does not exist yet")
endif()
file(MAKE_DIRECTORY "${DIR}/running")
file(WRITE "${DIR}/running/${NAME}" "")
execute_process(COMMAND "${CMAKE_COMMAND}" -E sleep "${SLEEP}")
file(GLOB RUNNING "${DIR}/running/*")
list(LENGTH RUNNING COUNT)
file(WRITE "${DIR}/${NAME}.seen" "${COUNT}")
file(REMOVE "${DIR}/running/${NAME}")
execute_process(COMMAND "${CMAKE_COMMAND}" -E echo "probe ${NAME} done")
message(NOTICE "probe ${NAME} note on stderr")
if(FAIL)
    message(FATAL_ERROR "probe ${NAME} fails on purpose")
endif()
