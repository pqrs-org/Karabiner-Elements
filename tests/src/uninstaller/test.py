import json
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parents[3] / "src/scripts/uninstaller.applescript"

UNINSTALL_SH_CHECK = (
    "test -f '/Applications/Karabiner-Elements.app/Contents/Resources/uninstall.sh'"
)
UNREGISTER_CORE_AGENTS = (
    "'/Applications/Karabiner-Elements.app/Contents/Helpers/"
    "Karabiner-Elements Non-Privileged Agents v3.app/Contents/MacOS/"
    "Karabiner-Elements Non-Privileged Agents v3' unregister-core-agents"
)
UNREGISTER_MULTITOUCH_EXTENSION_AGENT = (
    "'/Applications/Karabiner-Elements.app/Contents/Helpers/"
    "Karabiner-Elements Non-Privileged Agents v3.app/Contents/MacOS/"
    "Karabiner-Elements Non-Privileged Agents v3' "
    "unregister-multitouch-extension-agent"
)
DEACTIVATE_DRIVER = (
    "bash '/Library/Application Support/org.pqrs/"
    "Karabiner-DriverKit-VirtualHIDDevice/scripts/uninstall/deactivate_driver.sh'"
)
UNINSTALL_SH = (
    "bash '/Applications/Karabiner-Elements.app/Contents/Resources/uninstall.sh'"
)

EXPECTED_SUCCESS_EVENTS = [
    "dialog:Are you sure you want to remove Karabiner-Elements?",
    f"shell:{UNINSTALL_SH_CHECK}",
    f"shell:{UNREGISTER_CORE_AGENTS}",
    f"shell:{UNREGISTER_MULTITOUCH_EXTENSION_AGENT}",
    f"shell:{DEACTIVATE_DRIVER}",
    (
        "dialog:Removing Karabiner-Elements files.\n"
        "osascript will ask the administrator password to complete."
    ),
    f"shell-admin:{UNINSTALL_SH}",
    "dialog:Karabiner-Elements has been uninstalled.\nPlease restart macOS.",
]

HARNESS_HEADER = """\
property eventLog : {}
property failPattern : __FAIL_PATTERN__
property cancelConfirm : __CANCEL_CONFIRM__

on mockDisplayDialog(msg, btns)
    set end of eventLog to "dialog:" & msg
    if cancelConfirm then
        error "User canceled." number -128
    end if
    return {button returned:"OK"}
end mockDisplayDialog

on mockDisplayAlert(msg)
    set end of eventLog to "alert:" & msg
end mockDisplayAlert

on mockDoShellScript(cmd, withAdmin)
    if withAdmin then
        set end of eventLog to "shell-admin:" & cmd
    else
        set end of eventLog to "shell:" & cmd
    end if
    if failPattern is not "" and cmd contains failPattern then
        error "Command failed: " & cmd number 1
    end if
    return ""
end mockDoShellScript
"""

HARNESS_FOOTER = """
set AppleScript's text item delimiters to (character id 30)
return eventLog as text
"""


def instrument_script(
    source: str, fail_pattern: str = "", cancel_confirm: bool = False
) -> str:
    body = re.sub(
        r'do shell script ("(?:[^"\\]|\\.)*") with administrator privileges',
        r"my mockDoShellScript(\1, true)",
        source,
    )
    body = re.sub(
        r'do shell script ("(?:[^"\\]|\\.)*")',
        r"my mockDoShellScript(\1, false)",
        body,
    )
    body = re.sub(
        r'display dialog ("(?:[^"\\]|\\.)*") buttons (\{[^}]*\})',
        r"my mockDisplayDialog(\1, \2)",
        body,
    )
    body = re.sub(
        r'display alert ("(?:[^"\\]|\\.)*")',
        r"my mockDisplayAlert(\1)",
        body,
    )
    if (
        "do shell script" in body
        or "display dialog" in body
        or "display alert" in body
    ):
        raise AssertionError("Uninstrumented StandardAdditions call remains")

    header = HARNESS_HEADER.replace(
        "__FAIL_PATTERN__",
        json.dumps(fail_pattern),
    ).replace(
        "__CANCEL_CONFIRM__",
        "true" if cancel_confirm else "false",
    )
    return header + "\n" + body + "\n" + HARNESS_FOOTER


def run_uninstaller(fail_pattern: str = "", cancel_confirm: bool = False):
    script_text = instrument_script(
        SCRIPT.read_text(),
        fail_pattern=fail_pattern,
        cancel_confirm=cancel_confirm,
    )
    result = subprocess.run(
        ["/usr/bin/osascript", "-"],
        input=script_text,
        text=True,
        capture_output=True,
    )
    if result.returncode != 0:
        raise AssertionError(
            f"osascript failed ({result.returncode}): {result.stderr.strip()}"
        )
    output = result.stdout.rstrip("\n")
    return output.split("\x1e") if output else []


class UninstallerAppleScriptTests(unittest.TestCase):
    def test_compiles_with_osacompile(self):
        with tempfile.TemporaryDirectory() as temporary:
            compiled = Path(temporary) / "uninstaller.scpt"
            result = subprocess.run(
                ["/usr/bin/osacompile", "-o", str(compiled), str(SCRIPT)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertTrue(compiled.is_file())

    def test_succeeds_when_all_steps_succeed(self):
        self.assertEqual(run_uninstaller(), EXPECTED_SUCCESS_EVENTS)

    def test_continues_when_unregister_multitouch_extension_agent_fails(self):
        events = run_uninstaller(fail_pattern="unregister-multitouch-extension-agent")
        self.assertEqual(events, EXPECTED_SUCCESS_EVENTS)

    def test_aborts_when_unregister_core_agents_fails(self):
        events = run_uninstaller(fail_pattern="unregister-core-agents")
        self.assertEqual(
            events,
            [
                "dialog:Are you sure you want to remove Karabiner-Elements?",
                f"shell:{UNINSTALL_SH_CHECK}",
                f"shell:{UNREGISTER_CORE_AGENTS}",
                "alert:Failed to uninstall Karabiner-Elements.",
            ],
        )

    def test_aborts_when_deactivate_driver_fails(self):
        events = run_uninstaller(fail_pattern="deactivate_driver.sh")
        self.assertEqual(
            events,
            [
                "dialog:Are you sure you want to remove Karabiner-Elements?",
                f"shell:{UNINSTALL_SH_CHECK}",
                f"shell:{UNREGISTER_CORE_AGENTS}",
                f"shell:{UNREGISTER_MULTITOUCH_EXTENSION_AGENT}",
                f"shell:{DEACTIVATE_DRIVER}",
                "alert:Failed to uninstall Karabiner-Elements.",
            ],
        )

    def test_aborts_when_uninstall_sh_fails(self):
        events = run_uninstaller(fail_pattern=UNINSTALL_SH)
        self.assertEqual(
            events,
            [
                "dialog:Are you sure you want to remove Karabiner-Elements?",
                f"shell:{UNINSTALL_SH_CHECK}",
                f"shell:{UNREGISTER_CORE_AGENTS}",
                f"shell:{UNREGISTER_MULTITOUCH_EXTENSION_AGENT}",
                f"shell:{DEACTIVATE_DRIVER}",
                (
                    "dialog:Removing Karabiner-Elements files.\n"
                    "osascript will ask the administrator password to complete."
                ),
                f"shell-admin:{UNINSTALL_SH}",
                "alert:Failed to uninstall Karabiner-Elements.",
            ],
        )

    def test_reports_not_installed_when_uninstall_sh_is_missing(self):
        events = run_uninstaller(fail_pattern="test -f ")
        self.assertEqual(
            events,
            [
                "dialog:Are you sure you want to remove Karabiner-Elements?",
                f"shell:{UNINSTALL_SH_CHECK}",
                "alert:Karabiner-Elements is not installed.",
            ],
        )

    def test_reports_canceled_when_confirmation_dialog_is_canceled(self):
        events = run_uninstaller(cancel_confirm=True)
        self.assertEqual(
            events,
            [
                "dialog:Are you sure you want to remove Karabiner-Elements?",
                "alert:Karabiner-Elements uninstallation was canceled.",
            ],
        )


if __name__ == "__main__":
    unittest.main()
