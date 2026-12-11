# Packages a project into an application.
# Usage: PackageApp.py SampleProject.uproject OutputDirectory 5.2 Shipping Win64

import sys, json, winreg, os, shutil

ProjectPath = os.path.abspath(sys.argv[1])
OutPath = os.path.abspath(sys.argv[2])
EngineVersion = sys.argv[3]
BuildType = sys.argv[4]
PlatformType = sys.argv[5]
print("Project: " + ProjectPath + " (" + BuildType + ")")
print("Output: " + OutPath)

# utf-8-sig: accept a .uproject saved with or without a UTF-8 BOM.
with open(ProjectPath, "r", encoding="utf-8-sig") as f:
    ProjectManifest = json.loads(f.read())
ProjectVersion = ProjectManifest["EngineAssociation"]
print("Project engine UE" + ProjectVersion)
print("Building against UE" + EngineVersion)

def find_engine_path(version):
    # Try the legacy registry key first (older Epic Launcher / Installed Builds).
    try:
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE,
                            "SOFTWARE\\EpicGames\\Unreal Engine\\" + version,
                            0, winreg.KEY_READ | winreg.KEY_WOW64_64KEY) as key:
            return winreg.QueryValueEx(key, "InstalledDirectory")[0]
    except OSError:
        pass

    # Fall back: Epic Launcher's default install path.
    program_files = os.environ.get("ProgramFiles", r"C:\Program Files")
    default_path = os.path.join(program_files, "Epic Games", "UE_" + version)
    if os.path.isfile(os.path.join(default_path, "Engine", "Binaries", "Win64", "UnrealEditor.exe")):
        return default_path

    raise RuntimeError(
        "Could not find UE " + version + ": not in registry "
        "(HKLM\\SOFTWARE\\EpicGames\\Unreal Engine\\" + version + ") "
        "and not at " + default_path)

EnginePath = find_engine_path(EngineVersion)
print("Engine location: " + EnginePath)

if os.path.isdir(OutPath):
    print("Clearing output directory...")
    shutil.rmtree(OutPath)

UAT = EnginePath + '\\Engine\\Build\\BatchFiles\\RunUAT.bat'

Flags = '-project="' + ProjectPath + '" '
Flags += '-noP4 -Compressed '
Flags += '-platform=' + PlatformType + ' '
Flags += '-clientconfig=' + BuildType + ' '
Flags += '-serverconfig=' + BuildType + ' '
Flags += '-cook -allmaps -build -stage -pak -archive '
Flags += '-archivedirectory="' + OutPath + '"'

Command = '"' + UAT + '" BuildCookRun ' + Flags

# cmd /c "<cmd>" strips the outer quotes when the inner command also has
# quotes (paths with spaces, e.g. C:\Program Files\...). Wrapping the whole
# thing in an extra pair triggers cmd's "first-and-last quote stripping"
# rule, which then leaves the inner UAT path quoted exactly as intended.
print("Packaging...")
ReturnCode = os.system('"' + Command + '"')


# ---------------------------------------------------------------------------
# DisplayXR app manifest (issue #5)
#
# The game build itself writes <Project>/Binaries/Win64/<Exe>.displayxr.json
# (sidecar mode) from the DisplayXR Manifest settings in Config/DefaultEditor.ini
# (DisplayXRCore.Build.cs), and UAT stages it next to the real exe. Here we only
# add the optional registered-mode copy in %LOCALAPPDATA%\DisplayXR\apps\ when
# bRegisterWithDisplayXR is on, because only now is the final exe path known.
# ---------------------------------------------------------------------------

def register_with_displayxr_enabled(project_path):
    """bRegisterWithDisplayXR from the project's DefaultEditor.ini (default off)."""
    ini = os.path.join(os.path.dirname(project_path), "Config", "DefaultEditor.ini")
    if not os.path.isfile(ini):
        return False
    section = None
    enabled = False
    with open(ini, "r", encoding="utf-8-sig", errors="replace") as f:
        for line in f:
            line = line.strip()
            if line.startswith("[") and line.endswith("]"):
                section = line[1:-1]
            elif section == "/Script/DisplayXREditor.DisplayXRManifestSettings" and "=" in line:
                key, value = line.split("=", 1)
                if key.strip() == "bRegisterWithDisplayXR":
                    enabled = value.strip().strip('"').lower() == "true"
    return enabled


if ReturnCode == 0:
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import RegisterApp

    sidecars = RegisterApp.find_sidecars(OutPath)
    if not sidecars:
        print("WARN: no <exe>.displayxr.json in " + OutPath + " - the build wrote no DisplayXR app manifest "
              "(see the DisplayXR lines in the UnrealBuildTool log)")
    for sidecar in sidecars:
        print("DisplayXR app manifest: " + sidecar)
    if sidecars and register_with_displayxr_enabled(ProjectPath):
        for sidecar in sidecars:
            try:
                RegisterApp.register(sidecar)
            except (RuntimeError, OSError, ValueError) as e:
                print("WARN: registering with DisplayXR failed: " + str(e))

if ReturnCode == 0 and os.path.isdir(OutPath):
    directories = [f.path for f in os.scandir(OutPath) if f.is_dir()]
    for directory in directories:
        print("Exporting redist to " + directory)
        # distutils (copy_tree) was removed in Python 3.12. copytree with
        # dirs_exist_ok=True keeps its semantics here: merge into an existing
        # tree, overwrite existing files, copy metadata (copy2), follow symlinks.
        shutil.copytree(EnginePath + "\\Engine\\Extras\\Redist", directory + "\\Engine\\Extras\\Redist", dirs_exist_ok=True)

sys.exit(ReturnCode)
