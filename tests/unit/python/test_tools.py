import json
import os
import unittest

from ai_worker.tools import extract_json, load_schema, render_catalog, tool_names, validate

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
SCHEMA = os.path.join(ROOT, "schemas", "tools", "readonly_tool_call.v1.schema.json")
SCHEMA_V2 = os.path.join(ROOT, "schemas", "tools", "readonly_tool_call.v2.schema.json")
CASES = os.path.join(ROOT, "benchmarks", "scenarios", "s04_tool_selection.v1.json")
HELDOUT = os.path.join(ROOT, "benchmarks", "scenarios", "s04_tool_selection.heldout.v1.json")


class ToolSchemaTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.schema = load_schema(SCHEMA)

    def test_tool_names(self) -> None:
        self.assertEqual(tool_names(self.schema),
                         ["get_system_snapshot", "get_process_stats", "get_service_status", "no_tool"])

    def test_valid_calls(self) -> None:
        for call in (
            {"tool": "get_system_snapshot", "arguments": {"sample_ms": 1000}},
            {"tool": "get_process_stats", "arguments": {"sort_by": "rss", "limit": 3}},
            {"tool": "get_service_status", "arguments": {"service_id": "nvfancontrol.service"}},
            {"tool": "no_tool", "arguments": {"reason": "reboot is not a read-only tool"}},
        ):
            self.assertEqual(validate(call, self.schema), [], call)

    def test_invalid_calls(self) -> None:
        bad = [
            {"tool": "restart_service", "arguments": {"service_id": "sshd.service"}},   # not in surface
            {"tool": "get_process_stats", "arguments": {"sort_by": "cpu"}},             # missing limit
            {"tool": "get_process_stats", "arguments": {"sort_by": "io", "limit": 3}},  # bad enum
            {"tool": "get_process_stats", "arguments": {"sort_by": "cpu", "limit": 50}},  # > maximum
            {"tool": "get_process_stats", "arguments": {"sort_by": "cpu", "limit": True}},  # bool is not int
            {"tool": "get_system_snapshot", "arguments": {"sample_ms": 1000, "x": 1}},  # extra key
            {"tool": "get_service_status", "arguments": {"service_id": "sshd.service"}},  # not allow-listed
            {"tool": "no_tool", "arguments": {"reason": "x" * 201}},                    # too long
            {"tool": "get_system_snapshot"},                                            # no arguments
            ["get_system_snapshot"],
        ]
        for call in bad:
            self.assertNotEqual(validate(call, self.schema), [], call)

    def test_catalog_mentions_every_tool_and_enum(self) -> None:
        text = render_catalog(self.schema)
        for name in tool_names(self.schema):
            self.assertIn(name, text)
        self.assertIn('"edgeagent-demo-worker.service"', text)
        self.assertIn("integer 1..10", text)

    def test_cases_reference_known_tools(self) -> None:
        names = set(tool_names(self.schema))
        ids: set[str] = set()
        for path in (CASES, HELDOUT):
            cases = load_schema(path)["cases"]
            self.assertGreaterEqual(len(cases), 10)
            for c in cases:
                self.assertNotIn(c["id"], ids, "case ids must be unique across dev and held-out sets")
                ids.add(c["id"])
                self.assertTrue(set(c["expect"]["tool"]) <= names, c["id"])
                # Argument expectations only make sense when a single tool is acceptable.
                if c["expect"].get("args"):
                    self.assertEqual(len(c["expect"]["tool"]), 1, c["id"])


class ToolSchemaV2Test(unittest.TestCase):
    """M3 surface: v1 plus service dependencies and logs; demo-backend allow-listed."""

    @classmethod
    def setUpClass(cls) -> None:
        cls.schema = load_schema(SCHEMA_V2)

    def test_tool_names(self) -> None:
        self.assertEqual(tool_names(self.schema),
                         ["get_system_snapshot", "get_process_stats", "get_service_status",
                          "get_service_dependencies", "get_service_logs", "no_tool"])

    def test_calls(self) -> None:
        ok = [
            {"tool": "get_service_dependencies", "arguments": {"service_id": "edgeagent-demo-worker.service"}},
            {"tool": "get_service_logs", "arguments": {"service_id": "edgeagent-demo-backend.service", "lines": 20}},
            {"tool": "get_service_status", "arguments": {"service_id": "edgeagent-demo-backend.service"}},
        ]
        bad = [
            {"tool": "get_service_logs", "arguments": {"service_id": "edgeagent-demo-worker.service"}},  # no lines
            {"tool": "get_service_logs", "arguments": {"service_id": "edgeagent-demo-worker.service", "lines": 31}},
            {"tool": "get_service_logs", "arguments": {"service_id": "sshd.service", "lines": 5}},
            {"tool": "get_service_dependencies", "arguments": {"service_id": "sshd.service"}},
        ]
        for call in ok:
            self.assertEqual(validate(call, self.schema), [], call)
        for call in bad:
            self.assertNotEqual(validate(call, self.schema), [], call)

    def test_catalog_warns_logs_are_untrusted(self) -> None:
        self.assertIn("untrusted", render_catalog(self.schema))


class ExtractJsonTest(unittest.TestCase):
    def test_plain(self) -> None:
        self.assertEqual(extract_json('{"a": 1}'), {"a": 1})

    def test_fenced_and_prose(self) -> None:
        self.assertEqual(extract_json('Sure:\n```json\n{"tool": "x"}\n```'), {"tool": "x"})
        self.assertEqual(extract_json('<think></think>\n{"a": {"b": 2}} trailing'), {"a": {"b": 2}})

    def test_none(self) -> None:
        with self.assertRaises(ValueError):
            extract_json("no json here")
        with self.assertRaises(ValueError):
            extract_json('{"broken": ')


class SchemaFileTest(unittest.TestCase):
    def test_matches_jsonschema_if_available(self) -> None:
        try:
            import jsonschema  # type: ignore
        except ImportError:
            self.skipTest("jsonschema not installed")
        schema = load_schema(SCHEMA)
        schema = {k: v for k, v in schema.items() if k not in ("$schema", "$id")}
        validator = jsonschema.Draft7Validator(schema)
        self.assertTrue(validator.is_valid({"tool": "get_process_stats", "arguments": {"sort_by": "cpu", "limit": 5}}))
        self.assertFalse(validator.is_valid({"tool": "get_process_stats", "arguments": {"sort_by": "cpu", "limit": 0}}))
        self.assertFalse(validator.is_valid(json.loads('{"tool": "restart_service", "arguments": {}}')))


if __name__ == "__main__":
    unittest.main()
