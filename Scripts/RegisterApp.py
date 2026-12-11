# Registers a packaged Unreal build with DisplayXR (registered-mode app manifest).
# Usage: RegisterApp.py <packaged folder | game exe | .displayxr.json> [--force]
#
# Every Win64 game build already carries the sidecar manifest
# <Project>/Binaries/Win64/<Exe>.displayxr.json next to the real exe. Workspace
# controllers (the DisplayXR Shell is the reference) only scan fixed folders,
# so a build that lives anywhere else is listed once a copy of that manifest,
# with "exe_path" set, sits in %LOCALAPPDATA%\DisplayXR\apps\. This script
# writes that copy and its icons. Spec: displayxr-runtime
# docs/specs/runtime/displayxr-app-manifest.md (sections 2.2, 5).
#
# The copy is named after the exe (<Exe>.displayxr.json, as the spec
# recommends), so Development and Shipping builds of one project get separate
# entries. If that file already registers a different exe that still exists,
# nothing is written unless --force is given. Older registrations of the same
# build under another file name (the same exe, or the launcher exe at the
# package root) are removed.

import hashlib, json, os, re, sys, time

SIDECAR_SUFFIX = ".displayxr.json"


def find_sidecars(root):
    """Sidecar manifests under a packaged folder whose sibling exe exists."""
    found = []
    for dirpath, dirnames, filenames in os.walk(root):
        # Skip the big content trees; the exe is in <Project>/Binaries/Win64.
        dirnames[:] = [d for d in dirnames if d not in ("Content", "Engine", "Saved")]
        for name in filenames:
            if name.lower().endswith(SIDECAR_SUFFIX):
                exe = os.path.join(dirpath, name[:-len(SIDECAR_SUFFIX)] + ".exe")
                if os.path.isfile(exe):
                    found.append(os.path.join(dirpath, name))
    return sorted(found)


def resolve_sidecar(path):
    """Accepts a packaged folder, an exe or a sidecar; returns the sidecar path."""
    path = os.path.abspath(path)
    if os.path.isdir(path):
        sidecars = find_sidecars(path)
        if len(sidecars) == 1:
            return sidecars[0]
        if not sidecars:
            raise RuntimeError("no <exe>.displayxr.json next to an exe under " + path +
                               " (was it built with the DisplayXR plugin?)")
        raise RuntimeError("several manifests under " + path + "; pass the exe instead:\n  " +
                           "\n  ".join(sidecars))
    if path.lower().endswith(SIDECAR_SUFFIX):
        return path
    if path.lower().endswith(".exe"):
        sidecar = path[:-4] + SIDECAR_SUFFIX
        if os.path.isfile(sidecar):
            return sidecar
        raise RuntimeError("no " + os.path.basename(sidecar) + " next to " + path +
                           ". Pass the game exe in <Project>/Binaries/Win64, not the launcher at the package root.")
    raise RuntimeError("expected a folder, an .exe or a .displayxr.json: " + path)


def same_path(a, b):
    return os.path.normcase(os.path.normpath(a)) == os.path.normcase(os.path.normpath(b))


def copy_icon(src, dst):
    """Copies an icon unless identical. A running shell may hold the old one open."""
    with open(src, "rb") as f:
        data = f.read()
    if os.path.isfile(dst):
        try:
            with open(dst, "rb") as f:
                if f.read() == data:
                    return True
        except OSError:
            pass
    for attempt in range(5):
        try:
            with open(dst, "wb") as f:
                f.write(data)
            return True
        except OSError as e:
            if attempt == 4:
                print("WARN: could not write " + dst + " (" + str(e) + "); is the DisplayXR Shell running?")
                return os.path.isfile(dst)
            time.sleep(0.12)


def registration_key(exe_path):
    """File name stem of the registered copy: the exe base name. A name that
    sanitizing changes gets a short hash of the original, so two non-ASCII
    names of one length stay apart."""
    base = os.path.splitext(os.path.basename(exe_path))[0]
    key = re.sub(r"[^A-Za-z0-9._-]", "_", base)
    if key != base:
        key += "-" + hashlib.sha1(base.encode("utf-8")).hexdigest()[:8]
    return key


def superseded_registrations(apps_dir, reg_path, exe_path):
    """Other registrations of this build: the same exe, or the launcher exe at
    the package root (<Root>/<Project>.exe for <Root>/<Project>/Binaries/Win64/<Exe>.exe)."""
    exe_dir = os.path.dirname(exe_path)
    launcher = None
    if (os.path.basename(exe_dir).lower() == "win64"
            and os.path.basename(os.path.dirname(exe_dir)).lower() == "binaries"):
        project_dir = os.path.dirname(os.path.dirname(exe_dir))
        launcher = os.path.join(os.path.dirname(project_dir), os.path.basename(project_dir) + ".exe")
    found = []
    for name in sorted(os.listdir(apps_dir)):
        path = os.path.join(apps_dir, name)
        if not name.lower().endswith(SIDECAR_SUFFIX) or same_path(path, reg_path):
            continue
        try:
            with open(path, "r", encoding="utf-8-sig") as f:
                other = json.load(f)
        except (OSError, ValueError):
            continue
        other_exe = other.get("exe_path") or ""
        if other_exe and (same_path(other_exe, exe_path) or
                          (launcher and same_path(other_exe, launcher))):
            found.append((path, other))
    return found


def register(path, force=False):
    """Writes the registered manifest for a packaged build. Returns True on success."""
    sidecar_path = resolve_sidecar(path)
    sidecar_dir = os.path.dirname(sidecar_path)
    exe_path = sidecar_path[:-len(SIDECAR_SUFFIX)] + ".exe"
    if not os.path.isfile(exe_path):
        raise RuntimeError("no exe next to " + sidecar_path)

    # utf-8-sig: tolerate a BOM.
    with open(sidecar_path, "r", encoding="utf-8-sig") as f:
        manifest = json.load(f)
    if not manifest.get("name"):
        raise RuntimeError("manifest has no name: " + sidecar_path)
    key = registration_key(exe_path)

    local_appdata = os.environ.get("LOCALAPPDATA")
    if not local_appdata:
        raise RuntimeError("LOCALAPPDATA is not set")
    apps_dir = os.path.join(local_appdata, "DisplayXR", "apps")
    reg_path = os.path.join(apps_dir, key + SIDECAR_SUFFIX)

    if os.path.isfile(reg_path):
        try:
            with open(reg_path, "r", encoding="utf-8-sig") as f:
                old_exe = json.load(f).get("exe_path") or ""
        except (OSError, ValueError):
            old_exe = ""
        if old_exe and not same_path(old_exe, exe_path):
            if os.path.isfile(old_exe) and not force:
                print("WARN: " + reg_path + " already registers another build:\n"
                      "  registered: " + old_exe + "\n"
                      "  this build: " + exe_path + "\n"
                      "Not replaced. Run RegisterApp.py \"" + exe_path + "\" --force to replace it.")
                return False
            print("Replacing registration of " + old_exe +
                  (" (forced)" if os.path.isfile(old_exe) else " (that exe no longer exists)"))

    os.makedirs(apps_dir, exist_ok=True)
    registered = dict(manifest)
    registered["exe_path"] = exe_path
    # Icon paths resolve relative to the manifest, so the icons move with it.
    for field, dst_name in (("icon", key + ".png"), ("icon_3d", key + "_sbs.png")):
        rel = manifest.get(field)
        if not rel or (field == "icon_3d" and "icon" not in registered):
            registered.pop(field, None)  # spec: icon_3d requires icon
            continue
        src = os.path.join(sidecar_dir, rel)
        if os.path.isfile(src) and copy_icon(src, os.path.join(apps_dir, dst_name)):
            registered[field] = dst_name
        else:
            print("WARN: icon " + src + " not available; registering without " + field)
            registered.pop(field, None)
    if "icon_3d" not in registered:
        registered.pop("icon_3d_layout", None)

    with open(reg_path, "w", encoding="utf-8", newline="\n") as f:
        json.dump(registered, f, indent=2, ensure_ascii=False)
        f.write("\n")

    # The shell keeps one entry per exe, so an older copy could shadow this one.
    keep = {os.path.normcase(registered.get(k, "")) for k in ("icon", "icon_3d")}
    for old_path, old in superseded_registrations(apps_dir, reg_path, exe_path):
        os.remove(old_path)
        for field in ("icon", "icon_3d"):
            icon = old.get(field) or ""
            icon_path = os.path.join(apps_dir, icon)
            if (icon and os.path.basename(icon) == icon and os.path.normcase(icon) not in keep
                    and os.path.isfile(icon_path)):
                try:
                    os.remove(icon_path)
                except OSError:
                    pass
        print("Removed older registration of this build: " + old_path + " (" + old.get("exe_path", "") + ")")
    print("Registered with DisplayXR: " + reg_path + " -> " + exe_path)
    return True


def main(argv):
    args = [a for a in argv if a != "--force"]
    if len(args) != 1:
        print("Usage: RegisterApp.py <packaged folder | game exe | .displayxr.json> [--force]")
        return 2
    try:
        return 0 if register(args[0], force="--force" in argv) else 1
    except (RuntimeError, OSError, ValueError) as e:
        print("ERROR: " + str(e))
        return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
