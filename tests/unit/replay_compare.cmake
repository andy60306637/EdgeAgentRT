# Runs `edgeagent-snapshot --replay` on a fixture and compares with expected.json.
execute_process(
    COMMAND ${CMD} --replay ${FIXTURE}/before ${FIXTURE}/after
    OUTPUT_VARIABLE actual
    RESULT_VARIABLE rc)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "edgeagent-snapshot exited with ${rc}")
endif()
file(READ ${FIXTURE}/expected.json expected)
string(STRIP "${actual}" actual)
string(STRIP "${expected}" expected)
if(NOT actual STREQUAL expected)
    message(FATAL_ERROR "replay output differs from expected.json\nactual:   ${actual}\nexpected: ${expected}")
endif()
