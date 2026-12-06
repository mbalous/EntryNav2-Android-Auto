#!/usr/bin/env python3
# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Report CI static analysis findings as GitHub Actions annotations."""

import json
import re
import subprocess
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

CLANG_DIAGNOSTIC = re.compile(r"^(.+?):(\d+):(\d+): (warning|error|fatal error): (.+)$")


def escape(value):
    return str(value).replace("%", "%25").replace("\r", "%0D").replace("\n", "%0A")


def annotate(level, title, message, file=None, line=None, column=None):
    fields = {"title": title}
    if file:
        try:
            path = Path(file).resolve().relative_to(Path.cwd())
        except ValueError:
            message = f"{file}: {message}"
        else:
            fields["file"] = path.as_posix()
            if line and int(line) > 0:
                fields["line"] = line
                if column and int(column) > 0:
                    fields["col"] = column
    properties = ",".join(
        f"{key}={escape(value).replace(':', '%3A').replace(',', '%2C')}" for key, value in fields.items()
    )
    print(f"::{level} {properties}::{escape(message)}")


def clang_tidy(command):
    with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True) as process:
        for line in process.stdout:
            match = CLANG_DIAGNOSTIC.match(line)
            if match:
                file, row, column, severity, message = match.groups()
                annotate("warning" if severity == "warning" else "error", "clang-tidy", message, file, row, column)
            else:
                print(line, end="")
        return int(process.wait() != 0)


def cppcheck(command):
    result = subprocess.run([*command, "--quiet", "--xml", "--xml-version=2"], stderr=subprocess.PIPE, check=False)
    if result.returncode:
        sys.stderr.buffer.write(result.stderr)
        return 1
    findings = ET.fromstring(result.stderr).find("errors")
    if findings is None:
        raise ValueError("cppcheck report is missing its errors element")

    failed = False
    for finding in findings.iter("error"):
        level = "error" if finding.attrib["severity"] in {"error", "internal"} else "warning"
        failed |= level == "error"
        location = finding.find("location")
        position = location.attrib if location is not None else {}
        annotate(
            level,
            f"cppcheck: {finding.attrib['id']}",
            finding.attrib["msg"],
            position.get("file"),
            position.get("line"),
            position.get("column"),
        )
    return int(failed)


def shellcheck(command):
    result = subprocess.run([*command, "--format=json1"], stdout=subprocess.PIPE, check=False)
    if result.returncode not in (0, 1):
        sys.stderr.buffer.write(result.stdout)
        return 1

    findings = json.loads(result.stdout)["comments"]
    if bool(findings) != (result.returncode == 1):
        raise ValueError("ShellCheck report does not match its exit status")

    failed = False
    for finding in findings:
        level = "error" if finding["level"] == "error" else "warning"
        failed |= level == "error"
        annotate(
            level,
            f"ShellCheck: SC{finding['code']}",
            finding["message"],
            finding["file"],
            finding["line"],
            finding["column"],
        )
    return int(failed)


if __name__ == "__main__":
    analyzers = {"run-clang-tidy": clang_tidy, "cppcheck": cppcheck, "shellcheck": shellcheck}
    sys.exit(analyzers[sys.argv[1]](sys.argv[1:]))
