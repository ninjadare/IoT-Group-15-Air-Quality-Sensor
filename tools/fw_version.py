# PlatformIO pre-build script: bakes the git commit into the firmware as FW_GIT so every board
# prints which build it runs at boot (STRIDE / unsigned-updates: an unexpected firmware is visible
# in the PC logs). "-dirty" means it was built from uncommitted changes.
Import("env")  # noqa: F821  (provided by PlatformIO)
import subprocess

def git(*args):
    return subprocess.run(["git", *args], cwd=env["PROJECT_DIR"], capture_output=True, text=True)  # noqa: F821

h = git("rev-parse", "--short", "HEAD").stdout.strip() or "nogit"
if git("diff", "--quiet", "HEAD", "--", ".").returncode != 0:
    h += "-dirty"
env.Append(CPPDEFINES=[("FW_GIT", env.StringifyMacro(h))])  # noqa: F821
