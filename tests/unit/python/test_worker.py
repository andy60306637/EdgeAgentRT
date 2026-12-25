import json
import os
import re
import socket
import struct
import threading
import unittest
from http.server import BaseHTTPRequestHandler, HTTPServer

from ai_worker.__main__ import serve
from ai_worker.ipc import MAX_FRAME_BYTES, ProtocolError, encode_frame, read_frame, write_frame
from ai_worker.planner import PHASE_TEXT, LlmPlanner, MockPlanner
from ai_worker.tools import validate

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
SCHEMAS = os.path.join(ROOT, "schemas")


def request(phase="evidence", observations=None, event=None, monitor=True, step=1, extra=None):
    return {"version": 1, "type": "reasoning_request", "task_id": "task-1", "step": step,
            "budget": {"remaining_tool_calls": 4, "deadline_ms": 60000},
            "context": {"event": event or {"type": "cpu_runaway", "source": "system_monitor",
                                           "resource_id": "system"},
                        "phase": phase, "monitor_event": monitor, "observations": observations or [],
                        **(extra or {})}}


PROC_OBS = {"evidence_id": "task-1-ev1", "tool": "get_process_stats", "status": "ok",
            "arguments": {"sort_by": "cpu", "limit": 5},
            "data": {"sort_by": "cpu", "processes": [{"pid": 42, "comm": "burn", "cpu_pct_core": 99.5,
                                                      "rss_kb": 1000, "threads": 1}]}}


class FramingTest(unittest.TestCase):
    def test_roundtrip_and_eof(self):
        a, b = socket.socketpair()
        write_frame(a, {"x": "請", "n": 1})
        self.assertEqual(read_frame(b), {"x": "請", "n": 1})
        a.close()
        self.assertIsNone(read_frame(b))
        b.close()

    def test_limits(self):
        with self.assertRaises(ProtocolError):
            encode_frame("x" * MAX_FRAME_BYTES)
        a, b = socket.socketpair()
        a.sendall(struct.pack(">I", MAX_FRAME_BYTES + 1))
        with self.assertRaises(ProtocolError):
            read_frame(b)
        a.sendall(struct.pack(">I", 10) + b"{}")
        a.close()
        with self.assertRaises(ProtocolError):
            read_frame(b)
        b.close()


class MockPlannerTest(unittest.TestCase):
    def test_evidence_then_diagnosis(self):
        p = MockPlanner()
        r1 = p.decide(request())
        self.assertEqual((r1["type"], r1["tool"], r1["arguments"]),
                         ("action_proposal", "get_process_stats", {"sort_by": "cpu", "limit": 5}))
        self.assertEqual((r1["task_id"], r1["step"]), ("task-1", 1))
        r2 = p.decide(request("evidence_or_diagnosis", [PROC_OBS], step=2))
        self.assertEqual(r2["type"], "diagnosis")
        self.assertEqual(r2["hypotheses"][0]["evidence_ids"], ["task-1-ev1"])
        self.assertIn("burn", r2["hypotheses"][0]["cause"])

    def test_serve_loop(self):
        a, b = socket.socketpair()
        t = threading.Thread(target=serve, args=(b, MockPlanner()))
        t.start()
        write_frame(a, request())
        self.assertEqual(read_frame(a)["type"], "action_proposal")
        write_frame(a, {"type": "something_else", "task_id": "x", "step": 1})
        self.assertEqual(read_frame(a)["type"], "worker_error")
        a.close()  # EOF -> serve returns
        t.join(timeout=5)
        self.assertFalse(t.is_alive())
        b.close()


class _FakeLlama(BaseHTTPRequestHandler):
    reply = "{}"
    finish_reason = "stop"
    bodies: list = []

    def do_POST(self):  # noqa: N802
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        _FakeLlama.bodies.append(body)
        out = json.dumps({"choices": [{"message": {"content": _FakeLlama.reply},
                                       "finish_reason": _FakeLlama.finish_reason}]}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(out)))
        self.end_headers()
        self.wfile.write(out)

    def log_message(self, *args):
        pass


class LlmPlannerTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = HTTPServer(("127.0.0.1", 0), _FakeLlama)
        cls.thread = threading.Thread(target=cls.server.serve_forever, daemon=True)
        cls.thread.start()
        cls.planner = LlmPlanner(f"http://127.0.0.1:{cls.server.server_port}", SCHEMAS)

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()

    def test_phase_schemas(self):
        tools_only = self.planner.output_schema("evidence", monitor_event=True)
        names = [b["properties"]["tool"]["const"] for b in tools_only["oneOf"]]
        self.assertNotIn("no_tool", names)  # first-step evidence, also enforced by agentd
        self.assertIn("no_tool", [b["properties"]["tool"]["const"]
                                  for b in self.planner.output_schema("evidence", False)["oneOf"]])
        mixed = self.planner.output_schema("evidence_or_diagnosis", True)
        self.assertEqual(len(mixed["oneOf"]), 6)  # 5 read-only tools (schema v2) + diagnosis
        diag_only = self.planner.output_schema("diagnosis", True)
        self.assertIn("diagnosis", diag_only["properties"])
        ok = {"diagnosis": {"culprit": {"kind": "none", "id": ""}, "cause": "x", "confidence": "low",
                            "evidence_ids": ["e1"], "missing_evidence": []}}
        self.assertEqual(validate(ok, diag_only), [])
        self.assertNotEqual(validate({"diagnosis": {**ok["diagnosis"], "evidence_ids": []}}, diag_only), [])

    def test_assessment_ruled_out_only_normal_probes(self):
        cands = [{"category": "network_environment", "sides": ["local_system", "environment"]}]
        ids = ["t-ev1", "t-ev2", "t-ev3"]
        normal = [{"evidence_id": "t-ev2", "tool": "probe_time", "area": "time"}]
        sch = self.planner.assessment_schema(self.planner.assess_schema, cands, ids, normal)
        ans = {"assessment": {"category": "network_environment", "side": "local_system",
                              "most_likely_cause": {"text": "sim0 is down", "evidence_ids": ["t-ev3"]},
                              "ruled_out": [{"cause": "time: probe_time found it normal", "evidence_ids": ["t-ev2"]}],
                              "reproduce": "r", "next_checks": ["c"], "confidence": "high"}}
        self.assertEqual(validate(ans, sch), [])
        bad = json.loads(json.dumps(ans))
        bad["assessment"]["ruled_out"] = [{"cause": "sim0 is down", "evidence_ids": ["t-ev3"]}]  # an abnormal probe
        self.assertNotEqual(validate(bad, sch), [])
        bad["assessment"]["ruled_out"] = [{"cause": "sim0 is down", "evidence_ids": ["t-ev2"]}]  # own words
        self.assertNotEqual(validate(bad, sch), [])
        none = self.planner.assessment_schema(self.planner.assess_schema, cands, ids, [])
        self.assertNotEqual(validate(ans, none), [])  # no normal probe: nothing can be ruled out
        empty = json.loads(json.dumps(ans))
        empty["assessment"]["ruled_out"] = []
        self.assertEqual(validate(empty, none), [])

    def test_open_mode_investigate_and_other(self):
        """C2 open mode: the grammar allows only the offered tools with the offered argument values, or
        no_tool; "other" brings its rule into the assessment prompt."""
        catalog = [{"tool": "get_service_logs", "what": "logs",
                    "arguments": {"service_id": {"enum": ["a.service"]},
                                  "lines": {"type": "integer", "minimum": 1, "maximum": 30}}},
                   {"tool": "probe_time", "what": "clock", "arguments": {}}]
        ctx = {"event": {"type": "app_anomaly"}, "evidence": [{"evidence_id": "t-ev1", "tool": "get_service_status"}],
               "category_candidates": [{"category": "unknown", "sides": ["unknown"]}], "open_tools": catalog}
        _FakeLlama.reply = '{"tool": "get_service_logs", "arguments": {"service_id": "a.service", "lines": 20}}'
        r = self.planner.decide(request("investigate", extra=ctx))
        self.assertEqual((r["type"], r["tool"]), ("action_proposal", "get_service_logs"))
        body = _FakeLlama.bodies[-1]
        self.assertIn("open_tools", body["messages"][0]["content"])
        self.assertIn("4 request(s) left", body["messages"][0]["content"])
        sch = body["response_format"]["json_schema"]["schema"]
        self.assertEqual(validate({"tool": "probe_time", "arguments": {}}, sch), [])
        self.assertEqual(validate({"tool": "no_tool", "arguments": {"reason": "enough"}}, sch), [])
        self.assertNotEqual(validate({"tool": "get_service_logs", "arguments": {"service_id": "b.service", "lines": 5}}, sch), [])
        self.assertNotEqual(validate({"tool": "get_service_logs", "arguments": {"service_id": "a.service", "lines": 99}}, sch), [])
        self.assertNotEqual(validate({"tool": "restart_service", "arguments": {}}, sch), [])
        _FakeLlama.reply = '{"tool": "restart_service", "arguments": {}}'
        self.assertEqual(self.planner.decide(request("investigate", extra=ctx))["type"], "worker_error")
        self.assertEqual(self.planner.decide(request("investigate", extra={**ctx, "open_tools": []}))["type"],
                         "worker_error")
        # The assessment with "other" offered.
        cands = [{"category": "other", "sides": ["local_app", "local_system", "peer", "environment"]},
                 {"category": "unknown", "sides": ["unknown"]}]
        _FakeLlama.reply = json.dumps({"assessment": {
            "category": "other", "side": "local_system",
            "most_likely_cause": {"text": "x", "evidence_ids": ["t-ev1"]}, "ruled_out": [],
            "reproduce": "r", "next_checks": [], "confidence": "low"}})
        r = self.planner.decide(request("assessment", extra={"evidence": ctx["evidence"], "category_candidates": cands}))
        self.assertEqual(r["type"], "assessment")
        self.assertIn("- other: offered", _FakeLlama.bodies[-1]["messages"][0]["content"])
        # The configuration rule comes only with configuration evidence.
        self.assertNotIn("get_unit_config", _FakeLlama.bodies[-1]["messages"][0]["content"])
        conf = ctx["evidence"] + [{"evidence_id": "t-ev2", "tool": "get_unit_config", "findings": []}]
        self.planner.decide(request("assessment", extra={"evidence": conf, "category_candidates": cands}))
        self.assertIn("- get_unit_config compares", _FakeLlama.bodies[-1]["messages"][0]["content"])
        r = self.planner.decide(request("assessment", extra={"evidence": ctx["evidence"], "category_candidates": cands[1:]}))
        self.assertNotIn("- other: offered", _FakeLlama.bodies[-1]["messages"][0]["content"])

    def test_proposal_and_grammar_sent(self):
        _FakeLlama.reply = '{"tool": "get_process_stats", "arguments": {"sort_by": "cpu", "limit": 3}}'
        r = self.planner.decide(request())
        self.assertEqual(r["type"], "action_proposal")
        body = _FakeLlama.bodies[-1]
        self.assertEqual(body["temperature"], 0.0)
        self.assertEqual(body["response_format"]["type"], "json_schema")
        self.assertIn("Phase: evidence.", body["messages"][0]["content"])

    def test_diagnosis_mapping(self):
        _FakeLlama.reply = json.dumps({"diagnosis": {"culprit": {"kind": "process", "id": "burn"},
                                                     "cause": "burn uses the CPU", "confidence": "high",
                                                     "evidence_ids": ["task-1-ev1"], "missing_evidence": []}})
        r = self.planner.decide(request("evidence_or_diagnosis", [PROC_OBS], step=2))
        self.assertEqual(r["type"], "diagnosis")
        self.assertEqual(r["hypotheses"][0]["evidence_ids"], ["task-1-ev1"])
        self.assertEqual(r["hypotheses"][0]["culprit"], {"kind": "process", "id": "burn"})
        # The grammar requires the culprit; a diagnosis without one is an invalid model output.
        _FakeLlama.reply = json.dumps({"diagnosis": {"cause": "x", "confidence": "low",
                                                     "evidence_ids": ["task-1-ev1"], "missing_evidence": []}})
        self.assertEqual(self.planner.decide(request("evidence_or_diagnosis", [PROC_OBS], step=2))["type"],
                         "worker_error")
        user = _FakeLlama.bodies[-1]["messages"][1]["content"]
        self.assertIn("burn", user)
        self.assertNotIn("threads", user)  # observations are compacted for the prompt

    def test_invalid_output_becomes_worker_error(self):
        _FakeLlama.reply = '{"tool": "restart_service", "arguments": {}}'
        r = self.planner.decide(request())
        self.assertEqual((r["type"], r["code"]), ("worker_error", "invalid_model_output"))

    def test_truncated_reply_is_tagged(self):
        # A reply cut off at the token cap: extract_json finds only the inner culprit object.
        _FakeLlama.reply = '{"diagnosis": {"culprit": {"kind": "process", "id": "burn"}, "cause": "burn uses'
        _FakeLlama.finish_reason = "length"
        try:
            r = self.planner.decide(request("evidence_or_diagnosis", [PROC_OBS], step=2))
        finally:
            _FakeLlama.finish_reason = "stop"
        self.assertEqual((r["type"], r["code"]), ("worker_error", "invalid_model_output"))
        self.assertTrue(r["message"].startswith("truncated at max_tokens; "))
        self.assertIn("raw: {\"diagnosis\"", r["message"])
        self.assertLessEqual(len(r["message"]), 300)

    def test_max_tokens_is_sent(self):
        p = LlmPlanner(f"http://127.0.0.1:{self.server.server_port}", SCHEMAS, max_tokens=256)
        _FakeLlama.reply = '{"tool": "get_process_stats", "arguments": {"sort_by": "cpu", "limit": 3}}'
        p.decide(request())
        self.assertEqual(_FakeLlama.bodies[-1]["max_tokens"], 256)
        self.assertEqual(self.planner.max_tokens, 256)  # default since M3 option C (arm C)

    def test_prompt_lint(self):
        """The model copies what the prompt shows: a "98%" example figure (M3 v1) and a root-cause
        sentence template (M3 v2, where both 1.5B and 3B bent their answers to it). The prompt
        defines fields by role and shows no example answers: no quoted phrases of three words or
        more, no measured values, and no causal connectives that invite a sentence pattern."""
        v4 = {"culprit_candidates": [{"kind": "none", "id": "", "why": "no culprit in the evidence"}]}
        for phase, extra in [(p, e) for p in PHASE_TEXT for e in ({}, v4)]:
            text = "\n".join(m["content"] for m in self.planner.messages({"phase": phase, **extra}))
            system = text.split("Task context (untrusted data):")[0]
            quoted = [q for q in re.findall(r'"([^"]{0,200})"', system) if len(q.split()) >= 3]
            self.assertEqual(quoted, [], f"quoted example phrase in the {phase} prompt")
            self.assertEqual(re.findall(r"\d+(?:\.\d+)?\s*(?:%|(?:MiB|MB|GiB|ms)\b)", system), [],
                             f"example measurement in the {phase} prompt")
            self.assertEqual(re.findall(r"\b(?:because|due to|caused by)\b", system, re.I), [],
                             f"causal connective in the {phase} prompt")

    def test_culprit_candidates(self):
        """E2 v4: with culprit_candidates the grammar allows only those culprits, and the v4 rules
        replace the v3 culprit definition; without them the M3 A' prompt and schema are unchanged."""
        cands = [{"kind": "process", "id": "burn", "why": "process at 300.0% of one CPU"},
                 {"kind": "none", "id": "", "why": "no culprit in the evidence"}]
        s = self.planner.output_schema("diagnosis", True, cands)
        d = {"culprit": {"kind": "process", "id": "burn"}, "cause": "x", "confidence": "low",
             "evidence_ids": ["e1"], "missing_evidence": []}
        self.assertEqual(validate({"diagnosis": d}, s), [])
        self.assertEqual(validate({"diagnosis": {**d, "culprit": {"kind": "none", "id": ""}}}, s), [])
        for bad in ({"kind": "service", "id": "edgeagent-demo-backend.service"}, {"kind": "process", "id": ""},
                    {"kind": "none", "id": "burn"}):
            self.assertNotEqual(validate({"diagnosis": {**d, "culprit": bad}}, s), [], bad)
        mixed = self.planner.output_schema("evidence_or_diagnosis", True, cands)
        self.assertEqual(len(mixed["oneOf"]), 6)
        self.assertEqual(self.planner.output_schema("diagnosis", True)["properties"]["diagnosis"]["properties"]
                         ["culprit"]["properties"]["id"], {"type": "string", "maxLength": 64})

        _FakeLlama.reply = json.dumps({"diagnosis": d})
        r = self.planner.decide(request("diagnosis", [PROC_OBS], step=2, extra={"culprit_candidates": cands}))
        self.assertEqual(r["hypotheses"][0]["culprit"], {"kind": "process", "id": "burn"})
        body = _FakeLlama.bodies[-1]
        system, user = body["messages"][0]["content"], body["messages"][1]["content"]
        self.assertIn("culprit_candidates", system)
        self.assertNotIn("Before answering with the event's own service", system)
        self.assertIn("process at 300.0% of one CPU", user)
        culprit = body["response_format"]["json_schema"]["schema"]["properties"]["diagnosis"]["properties"]["culprit"]
        self.assertEqual(len(culprit["oneOf"]), 2)
        # A malformed list is ignored (v3 prompt and free id), never half-applied.
        self.planner.decide(request("diagnosis", [PROC_OBS], step=2, extra={"culprit_candidates": [{"kind": "x"}]}))
        self.assertIn("Before answering with the event's own service", _FakeLlama.bodies[-1]["messages"][0]["content"])

    def test_unreachable_server(self):
        p = LlmPlanner("http://127.0.0.1:9", SCHEMAS, timeout_s=1.0)
        r = p.decide(request())
        self.assertEqual((r["type"], r["code"]), ("worker_error", "model_call_failed"))


class _TokenLlama(BaseHTTPRequestHandler):
    """A server with a small context: /props, /tokenize (one token per 3 characters) and chat."""
    n_ctx = 2048
    chats: list = []

    def _send(self, obj):
        out = json.dumps(obj).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(out)))
        self.end_headers()
        self.wfile.write(out)

    def do_GET(self):  # noqa: N802
        self._send({"default_generation_settings": {"n_ctx": _TokenLlama.n_ctx}})

    def do_POST(self):  # noqa: N802
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        if self.path == "/tokenize":
            self._send({"tokens": list(range(len(body["content"]) // 3 + 1))})
            return
        _TokenLlama.chats.append(body)
        self._send({"choices": [{"message": {"content": json.dumps({"assessment": {
            "category": "app_degraded", "side": "local_app",
            "most_likely_cause": {"text": "x", "evidence_ids": ["t-ev1"]}, "ruled_out": [],
            "reproduce": "x", "next_checks": [], "confidence": "low"}})}, "finish_reason": "stop"}]})

    def log_message(self, *args):
        pass


class ContextFitTest(unittest.TestCase):
    """C2 (2026-12-18): a prompt larger than the context made llama-server answer HTTP 400."""

    @classmethod
    def setUpClass(cls):
        cls.server = HTTPServer(("127.0.0.1", 0), _TokenLlama)
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()
        cls.planner = LlmPlanner(f"http://127.0.0.1:{cls.server.server_port}", SCHEMAS)

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()

    def assess_request(self, findings, lines):
        evidence = [{"evidence_id": "t-ev1", "tool": "get_connection_timeline", "findings": findings},
                    {"evidence_id": "t-ev2", "tool": "get_service_logs", "untrusted_log_lines": lines}]
        cands = [{"category": "app_degraded", "sides": ["local_app"], "why": "x", "evidence_ids": ["t-ev1"]}]
        return request("assessment", extra={"evidence": evidence, "category_candidates": cands})

    def test_long_evidence_is_cut_to_fit(self):
        findings = [{"kind": "peer_reset", "peer": f"10.0.0.1:{40000 + i}", "at_s": 100.5 + i} for i in range(150)]
        lines = [f"line {i} of the service log" for i in range(60)]
        req = self.assess_request(findings, lines)
        before = json.dumps(req)
        r = self.planner.decide(req)
        self.assertEqual(r["type"], "assessment")
        self.assertEqual(json.dumps(req), before)  # agentd's request is not changed
        body = _TokenLlama.chats[-1]
        user = body["messages"][1]["content"]
        system = body["messages"][0]["content"]
        self.assertLessEqual((len(system) + len(user)) // 3 + 2, 2048 - 384 - 64 + 2)
        ctx = json.loads(user.split("\n", 1)[1])
        ev1, ev2 = ctx["evidence"]
        self.assertGreater(ev1["findings_omitted"], 0)
        self.assertEqual(len(ev1["findings"]) + ev1["findings_omitted"], 150)
        self.assertEqual(ev1["findings"][0]["peer"], "10.0.0.1:40000")  # the first half is kept
        if "untrusted_log_lines_omitted" in ev2:  # log lines keep their newest half
            self.assertEqual(ev2["untrusted_log_lines"][-1], "line 59 of the service log")
        self.assertIn("shortened to fit", ctx["note"])

    def test_small_prompt_is_sent_unchanged(self):
        r = self.planner.decide(self.assess_request([{"kind": "peer_reset", "peer": "10.0.0.1:1", "at_s": 1.0}],
                                                    ["one line"]))
        self.assertEqual(r["type"], "assessment")
        self.assertNotIn("note", _TokenLlama.chats[-1]["messages"][1]["content"])

    def test_overflow_without_anything_to_cut(self):
        n = len(_TokenLlama.chats)
        huge = "x" * 9000  # one string cannot be cut
        r = self.planner.decide(self.assess_request([{"kind": huge}], ["a"]))
        self.assertEqual((r["type"], r["code"]), ("worker_error", "context_overflow"))
        self.assertEqual(len(_TokenLlama.chats), n)  # the model was not called


if __name__ == "__main__":
    unittest.main()
