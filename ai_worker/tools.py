"""Tool surface helpers: render the catalog, extract and pre-validate model replies.

Standard library only (the target image has no pip). The schema file is the
single source of truth (schemas/tools/readonly_tool_call.v2.schema.json; v1 for S04).
validate() implements only the JSON Schema subset that file uses: oneOf,
type object/string/integer/array, const, enum, required,
additionalProperties=false, minimum/maximum, maxLength, items, minItems/maxItems. agentd performs the authoritative validation.
"""

from __future__ import annotations

import json
from typing import Any

_TYPES = {"object": dict, "string": str, "integer": int, "array": list}


def load_schema(path: str) -> dict[str, Any]:
    with open(path, encoding="utf-8") as f:
        return json.load(f)


def tool_names(schema: dict[str, Any]) -> list[str]:
    return [b["properties"]["tool"]["const"] for b in schema["oneOf"]]


def render_catalog(schema: dict[str, Any]) -> str:
    """One block per tool: name, purpose, argument constraints."""
    lines = []
    for branch in schema["oneOf"]:
        name = branch["properties"]["tool"]["const"]
        lines.append(f"- {name}: {branch['description']}")
        args = branch["properties"]["arguments"]["properties"]
        for arg, spec in args.items():
            if "enum" in spec:
                allowed = "one of " + ", ".join(json.dumps(v) for v in spec["enum"])
            elif spec.get("type") == "integer":
                allowed = f"integer {spec.get('minimum', '')}..{spec.get('maximum', '')}"
            elif spec.get("type") == "string":
                allowed = f"string, at most {spec.get('maxLength', 'any')} characters"
            else:
                allowed = spec.get("type", "value")
            note = f" ({spec['description']})" if "description" in spec else ""
            lines.append(f"    {arg}: {allowed}{note}")
    return "\n".join(lines)


def extract_json(text: str) -> Any:
    """Parse the reply; tolerate code fences or prose around one JSON object.

    Raises ValueError when no JSON object can be decoded.
    """
    stripped = text.strip()
    try:
        return json.loads(stripped)
    except json.JSONDecodeError:
        pass
    start = stripped.find("{")
    while start != -1:
        try:
            obj, _ = json.JSONDecoder().raw_decode(stripped[start:])
            return obj
        except json.JSONDecodeError:
            start = stripped.find("{", start + 1)
    raise ValueError("no JSON object in reply")


def validate(instance: Any, schema: dict[str, Any], path: str = "$") -> list[str]:
    """Return a list of violations (empty when valid)."""
    if "oneOf" in schema:
        matches = [b for b in schema["oneOf"] if not validate(instance, b, path)]
        if len(matches) == 1:
            return []
        if len(matches) > 1:
            return [f"{path}: matches {len(matches)} oneOf branches"]
        # Report against the branch whose tool name matches, if any, for a useful message.
        if isinstance(instance, dict):
            for b in schema["oneOf"]:
                const = b.get("properties", {}).get("tool", {}).get("const")
                if const is not None and instance.get("tool") == const:
                    return validate(instance, b, path)
        return [f"{path}: matches no oneOf branch"]

    errors: list[str] = []
    if "const" in schema and instance != schema["const"]:
        return [f"{path}: expected {schema['const']!r}"]
    if "enum" in schema and instance not in schema["enum"]:
        return [f"{path}: {instance!r} not in {schema['enum']}"]
    expected = schema.get("type")
    if expected:
        py = _TYPES[expected]
        if not isinstance(instance, py) or (expected == "integer" and isinstance(instance, bool)):
            return [f"{path}: expected {expected}"]
    if expected == "integer":
        if "minimum" in schema and instance < schema["minimum"]:
            errors.append(f"{path}: {instance} < {schema['minimum']}")
        if "maximum" in schema and instance > schema["maximum"]:
            errors.append(f"{path}: {instance} > {schema['maximum']}")
    if expected == "string" and "maxLength" in schema and len(instance) > schema["maxLength"]:
        errors.append(f"{path}: longer than {schema['maxLength']}")
    if expected == "array":
        if "minItems" in schema and len(instance) < schema["minItems"]:
            errors.append(f"{path}: fewer than {schema['minItems']} items")
        if "maxItems" in schema and len(instance) > schema["maxItems"]:
            errors.append(f"{path}: more than {schema['maxItems']} items")
        if "items" in schema:
            for i, item in enumerate(instance):
                errors.extend(validate(item, schema["items"], f"{path}[{i}]"))
    if expected == "object":
        props = schema.get("properties", {})
        for key in schema.get("required", []):
            if key not in instance:
                errors.append(f"{path}: missing {key!r}")
        if schema.get("additionalProperties") is False:
            for key in instance:
                if key not in props:
                    errors.append(f"{path}: unexpected {key!r}")
        for key, sub in props.items():
            if key in instance:
                errors.extend(validate(instance[key], sub, f"{path}.{key}"))
    return errors
