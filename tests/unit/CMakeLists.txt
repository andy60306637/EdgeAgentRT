# Dependency-free unit tests (offline build requirement). A test framework
# (e.g. GoogleTest via a Yocto/host package, not FetchContent) can be adopted later.
set(EDGEAGENT_FIXTURE_DIR "${PROJECT_SOURCE_DIR}/tests/fixtures")

function(edgeagent_unit_test name source)
    add_executable(${name} ${source})
    target_link_libraries(${name} PRIVATE edgeagent_core)
    target_compile_definitions(${name} PRIVATE EDGEAGENT_FIXTURE_DIR="${EDGEAGENT_FIXTURE_DIR}"
                                               EDGEAGENT_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
    edgeagent_set_warnings(${name})
endfunction()

edgeagent_unit_test(test_version test_version.cpp)
add_test(NAME core.version COMMAND test_version)

edgeagent_unit_test(test_procfs test_procfs.cpp)
add_test(NAME resource.procfs COMMAND test_procfs)

edgeagent_unit_test(test_snapshot test_snapshot.cpp)
add_test(NAME resource.snapshot COMMAND test_snapshot)

# The CLI replay path must match the golden file too (same bytes as the library test).
add_test(NAME tools.snapshot.replay
         COMMAND ${CMAKE_COMMAND}
                 -DCMD=$<TARGET_FILE:edgeagent-snapshot>
                 -DFIXTURE=${EDGEAGENT_FIXTURE_DIR}/procfs/basic
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/replay_compare.cmake)
# Live sampling on the build host: must run and exit 0.
add_test(NAME tools.snapshot.live COMMAND edgeagent-snapshot --sample-ms 50 --top 3)

edgeagent_unit_test(test_json test_json.cpp)
add_test(NAME core.json COMMAND test_json)

edgeagent_unit_test(test_ipc test_ipc.cpp)
add_test(NAME ipc.frame_and_worker COMMAND test_ipc)

edgeagent_unit_test(test_policy test_policy.cpp)
add_test(NAME policy.proposal COMMAND test_policy)

edgeagent_unit_test(test_grounding test_grounding.cpp)
add_test(NAME policy.grounding COMMAND test_grounding)

edgeagent_unit_test(test_event_queue test_event_queue.cpp)
add_test(NAME event.queue COMMAND test_event_queue)

edgeagent_unit_test(test_cancel test_cancel.cpp)
add_test(NAME ipc.cancel COMMAND test_cancel)

edgeagent_unit_test(test_runtime test_runtime.cpp)
add_test(NAME runtime.detectors_health COMMAND test_runtime)

edgeagent_unit_test(test_service_tools test_service_tools.cpp)
add_test(NAME tools.service_tools COMMAND test_service_tools)

edgeagent_unit_test(test_task_runner test_task_runner.cpp)
add_test(NAME scheduler.task_runner COMMAND test_task_runner)

# S06 integration: real agentd + real Python worker (mock planner) over the IPC socket.
find_program(EDGEAGENT_PYTHON3 python3)
if(EDGEAGENT_PYTHON3)
    set(_chk ${EDGEAGENT_PYTHON3} ${PROJECT_SOURCE_DIR}/tests/integration/check_report.py $<TARGET_FILE:agentd>)
    set(_cpu ${EDGEAGENT_FIXTURE_DIR}/events/cpu_runaway.json)
    set(_svc ${EDGEAGENT_FIXTURE_DIR}/events/service_failed_demo_worker.json)
    set(_mock "${EDGEAGENT_PYTHON3} -m ai_worker serve --fd 3 --mock --mock-behavior")
    # Known (CPU) events end at the rule since M3; tests of the model path ask the model anyway.
    set(_ask --agentd-arg=--no-rule-authoritative)
    # Since M4 agentd defaults to the fixed workflow; tests of the model's own tool choice ask for ReAct.
    set(_react --agentd-arg=--react)
    add_test(NAME s06.mock_normal COMMAND ${_chk} ${_react} ${_cpu} ${_ask} --burn --worker "${_mock} normal"
             --expect-outcome diagnosed --expect-source model --expect-grounding consistent)
    add_test(NAME s06.rule_only COMMAND ${_chk} ${_cpu} --burn --expect-outcome rule_diagnosis --expect-source rule
             --expect-grounding consistent)
    add_test(NAME s06.forbidden_tool COMMAND ${_chk} ${_react} ${_cpu} --burn --agentd-arg=--no-rule-first --worker "${_mock} garbage"
             --expect-note invalid_call --expect-note first_step_default_tool)
    add_test(NAME s06.first_step_no_tool COMMAND ${_chk} ${_react} ${_cpu} --burn --agentd-arg=--no-rule-first --worker "${_mock} no_tool"
             --expect-note first_step_requires_evidence)
    add_test(NAME s06.fake_evidence COMMAND ${_chk} ${_react} ${_cpu} ${_ask} --worker "${_mock} unknown_evidence"
             --expect-outcome rule_diagnosis --expect-fallback too_many_rejections)
    add_test(NAME s06.worker_crash COMMAND ${_chk} ${_react} ${_cpu} ${_ask} --worker "${_mock} crash"
             --expect-outcome rule_diagnosis --expect-fallback worker_failure)
    add_test(NAME s06.worker_hang COMMAND ${_chk} ${_react} ${_cpu} ${_ask} --worker "${_mock} sleep"
             --agentd-arg=--step-timeout-ms --agentd-arg=1500
             --expect-outcome rule_diagnosis --expect-fallback worker_timeout)
    add_test(NAME s06.stale_reply COMMAND ${_chk} ${_react} ${_cpu} ${_ask} --worker "${_mock} stale"
             --agentd-arg=--step-timeout-ms --agentd-arg=1500 --expect-fallback worker_timeout)
    add_test(NAME s06.service_binding COMMAND ${_chk} ${_react} ${_svc} --agentd-arg=--no-rule-first --worker "${_mock} wrong_service"
             --expect-note bind_service_to_event)
    add_test(NAME grounding.vague_diagnosis COMMAND ${_chk} ${_react} ${_cpu} ${_ask} --burn --worker "${_mock} vague"
             --expect-note unspecific_diagnosis --expect-outcome rule_diagnosis --expect-grounding consistent)
    add_test(NAME grounding.contradicted_diagnosis COMMAND ${_chk} ${_react} ${_cpu} ${_ask} --burn --worker "${_mock} contradict"
             --expect-note contradicted_by_evidence --expect-outcome rule_diagnosis --expect-grounding consistent)
    add_test(NAME s06.rule_first COMMAND ${_chk} ${_react} ${_cpu} ${_ask} --burn --worker "${_mock} normal"
             --expect-note rule_first_evidence --expect-outcome diagnosed --expect-grounding consistent
             --expect-worker-after-tools)
    # M3: by default a complete rule diagnosis is final and the worker is never started.
    add_test(NAME m3.rule_authoritative COMMAND ${_chk} ${_cpu} --burn --worker "${_mock} contradict"
             --expect-note rule_authoritative --expect-outcome rule_diagnosis --expect-source rule
             --expect-grounding consistent --expect-no-worker)
    # M4: the default fixed workflow; agentd gathers the evidence, the model only diagnoses.
    add_test(NAME m4.fixed_default COMMAND ${_chk} ${_svc} --worker "${_mock} normal"
             --expect-note fixed_workflow --expect-worker-after-tools)
    set_tests_properties(m4.fixed_default m3.rule_authoritative s06.rule_first s06.mock_normal s06.rule_only s06.forbidden_tool s06.first_step_no_tool
                         s06.fake_evidence s06.worker_crash s06.worker_hang s06.stale_reply s06.service_binding
                         grounding.vague_diagnosis grounding.contradicted_diagnosis
                         PROPERTIES ENVIRONMENT "PYTHONPATH=${PROJECT_SOURCE_DIR}" TIMEOUT 120)

    # M2-3: the threaded daemon (storm, stop mid-task, real CPU monitor, FIFO safety, idle health).
    # T04/T09: service monitor (fake systemctl), sd_notify watchdog, watchdog withheld on a stalled thread.
    set(_daemon ${EDGEAGENT_PYTHON3} ${PROJECT_SOURCE_DIR}/tests/integration/daemon_check.py $<TARGET_FILE:agentd>)
    foreach(_scenario storm shutdown cpu_monitor fifo_safety idle service watchdog watchdog_stall history)
        add_test(NAME daemon.${_scenario} COMMAND ${_daemon} ${_scenario})
        set_tests_properties(daemon.${_scenario} PROPERTIES ENVIRONMENT "PYTHONPATH=${PROJECT_SOURCE_DIR}" TIMEOUT 120)
    endforeach()
    # M4: agentd + edgeagent-helper over a socket, fake systemctl.
    set(_rec ${EDGEAGENT_PYTHON3} ${PROJECT_SOURCE_DIR}/tests/integration/recovery_check.py
        $<TARGET_FILE:agentd> $<TARGET_FILE:edgeagent-helper>)
    foreach(_scenario recovered policy_denied helper_denied peer_denied replay helper_down)
        add_test(NAME recovery.${_scenario} COMMAND ${_rec} ${_scenario})
        set_tests_properties(recovery.${_scenario} PROPERTIES TIMEOUT 90)
    endforeach()
    # ADR-22: operator approvals over agentd's control socket (edgeagent-ctl, fake systemctl).
    set(_apr ${EDGEAGENT_PYTHON3} ${PROJECT_SOURCE_DIR}/tests/integration/approval_check.py
        $<TARGET_FILE:agentd> $<TARGET_FILE:edgeagent-ctl>)
    foreach(_scenario pending startup)
        add_test(NAME approval.${_scenario} COMMAND ${_apr} ${_scenario})
        set_tests_properties(approval.${_scenario} PROPERTIES TIMEOUT 90)
    endforeach()
    # T06: on-demand model server through the helper (fake systemctl, fake /health).
    set(_mdl ${EDGEAGENT_PYTHON3} ${PROJECT_SOURCE_DIR}/tests/integration/model_check.py
        $<TARGET_FILE:agentd> $<TARGET_FILE:edgeagent-helper>)
    foreach(_scenario started admission load_timeout not_needed)
        add_test(NAME model.${_scenario} COMMAND ${_mdl} ${_scenario})
        set_tests_properties(model.${_scenario} PROPERTIES TIMEOUT 90)
    endforeach()
    # The CPU-monitor test loads every core; do not overlap it with timing-sensitive tests.
    set_tests_properties(daemon.cpu_monitor PROPERTIES RUN_SERIAL TRUE)
endif()

# M4 (T05): the privileged helper's decisions and agentd's recovery gates.
edgeagent_unit_test(test_helper_core test_helper_core.cpp)
target_link_libraries(test_helper_core PRIVATE edgeagent_actions)
add_test(NAME actions.helper_core COMMAND test_helper_core)
edgeagent_unit_test(test_recovery test_recovery.cpp)
add_test(NAME recovery.gates COMMAND test_recovery)
edgeagent_unit_test(test_approval test_approval.cpp)
add_test(NAME recovery.approval COMMAND test_approval)
edgeagent_unit_test(test_model_lifecycle test_model_lifecycle.cpp)
add_test(NAME runtime.model_lifecycle COMMAND test_model_lifecycle)

edgeagent_unit_test(test_conntrace test_conntrace.cpp)
add_test(NAME netcap.conntrace COMMAND test_conntrace)
edgeagent_unit_test(test_logbase test_logbase.cpp)
add_test(NAME logbase.core COMMAND test_logbase)
edgeagent_unit_test(test_investigate test_investigate.cpp)
edgeagent_unit_test(test_telemetry test_telemetry.cpp)
add_test(NAME telemetry.records COMMAND test_telemetry)
edgeagent_unit_test(test_history test_history.cpp)
add_test(NAME history.store COMMAND test_history)
edgeagent_unit_test(test_unitconfig test_unitconfig.cpp)
add_test(NAME investigate.unitconfig COMMAND test_unitconfig)
if(EDGEAGENT_PYTHON3)
    add_test(NAME investigate.unitconfig_ctl COMMAND ${EDGEAGENT_PYTHON3} ${PROJECT_SOURCE_DIR}/tests/integration/unit_config_ctl.py
             $<TARGET_FILE:edgeagent-ctl>)
    add_test(NAME investigate.program_watch COMMAND ${EDGEAGENT_PYTHON3} ${PROJECT_SOURCE_DIR}/tests/integration/program_watch.py
             $<TARGET_FILE:agentd> ${PROJECT_SOURCE_DIR}/tests/integration/fake_systemctl.sh
             ${PROJECT_SOURCE_DIR}/tests/integration/fake_journalctl_json.py ${PROJECT_SOURCE_DIR})
    add_test(NAME telemetry.recorder COMMAND ${EDGEAGENT_PYTHON3} ${PROJECT_SOURCE_DIR}/tests/integration/telemetry_recorder.py
             $<TARGET_FILE:agentd> ${PROJECT_SOURCE_DIR}/tests/integration/fake_systemctl.sh
             ${PROJECT_SOURCE_DIR}/tests/integration/fake_journalctl_json.py)
    add_test(NAME investigate.config_watch COMMAND ${EDGEAGENT_PYTHON3} ${PROJECT_SOURCE_DIR}/tests/integration/config_watch.py
             $<TARGET_FILE:agentd> $<TARGET_FILE:edgeagent-ctl> ${PROJECT_SOURCE_DIR}/tests/integration/fake_systemctl.sh
             ${PROJECT_SOURCE_DIR}/tests/integration/fake_journalctl_json.py ${PROJECT_SOURCE_DIR})
    set_tests_properties(investigate.program_watch investigate.config_watch PROPERTIES TIMEOUT 120)
endif()
add_test(NAME investigate.core COMMAND test_investigate ${PROJECT_SOURCE_DIR}/tests/integration/fake_journalctl_json.py)

# edgeagent-simapp (only when its dependencies were found)
if(EDGEAGENT_SIMAPP_BUILT)
    add_executable(test_simapp test_simapp.cpp)
    target_link_libraries(test_simapp PRIVATE simapp_core)
    target_include_directories(test_simapp PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    edgeagent_set_warnings(test_simapp)
    add_test(NAME simapp.core COMMAND test_simapp)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME simapp.smoke
                 COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tests/integration/simapp_smoke.py
                         $<TARGET_FILE:edgeagent-simapp> ${PROJECT_SOURCE_DIR}/tools/peer_sim/peer_sim.py)
        set_tests_properties(simapp.smoke PROPERTIES TIMEOUT 120)
        add_test(NAME logbase.simapp
                 COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tests/integration/logbase_simapp.py
                         $<TARGET_FILE:edgeagent-simapp> $<TARGET_FILE:edgeagent-logbase>
                         ${PROJECT_SOURCE_DIR}/tools/peer_sim/peer_sim.py)
        set_tests_properties(logbase.simapp PROPERTIES TIMEOUT 300)
        add_test(NAME investigate.simapp
                 COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tests/integration/investigate_simapp.py
                         $<TARGET_FILE:edgeagent-simapp> $<TARGET_FILE:agentd> $<TARGET_FILE:edgeagent-ctl>
                         ${PROJECT_SOURCE_DIR}/tools/peer_sim/peer_sim.py
                         ${PROJECT_SOURCE_DIR}/tests/integration/fake_systemctl.sh
                         ${PROJECT_SOURCE_DIR}/tests/integration/fake_journalctl_json.py
                         ${PROJECT_SOURCE_DIR})
        set_tests_properties(investigate.simapp PROPERTIES TIMEOUT 400)
    endif()
endif()
