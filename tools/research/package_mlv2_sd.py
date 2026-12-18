"""Package a Mod Loader v2 build for the camera-side SD worker."""

import argparse
import hashlib
import io
import struct
import tarfile
from pathlib import Path

from project_paths import PROJECT_ROOT

SMOD_MAGIC = 0x444F4D53
SMOD_V2_FLAG_AUTO_ON = 8
# The ILCE-6400 FW 2.00 firmware mounts /tmp_bt itself, at 1 MiB, and the worker unpacks there.
TMP_BT_BYTES = 1024 * 1024
PAGE_BYTES = 4096
# What mlv2_guard.c prints in place of its writes when built with MLV2_SKIP_POKE.
SKIP_POKE_MARK = b"SKIP_POKE plan=6 writes=0"
# The shipped joint MLV2.TAR. The patch-exit package must hold exactly this one, so that it and the
# shipped package differ only in the worker.
SHIPPED_JOINT_TAR_SHA256 = "eb341b97f493333526413acea0b85bb7e46634ac0f485c1d93218c640d72b36b"


def _tmpfs_pages(size: int) -> int:
    """Pages a tmpfs file takes on the camera's kernel 3.0.27: whole pages, and past 16 of them its
    index pages, which kernels before 3.1 also charge to the mount."""
    pages = -(-size // PAGE_BYTES)
    return pages + (1 + -(-pages // 1024) if pages > 16 else 0)


def tmp_bt_peak(archive: bytes) -> int:
    """Peak bytes of /tmp_bt that sd_boot_ilce6400.sh uses to unpack this MLV2.TAR.

    The peak is the end of the unpack, when card.tar still lies beside all its members. The worker's own
    receipt and check.log are counted as one page each. Anything else the firmware keeps there is not.
    """
    with tarfile.open(fileobj=io.BytesIO(archive), mode="r:") as card:
        sizes = [member.size for member in card.getmembers() if member.isfile()]
    worker_files = 2
    return PAGE_BYTES * (_tmpfs_pages(len(archive)) + sum(map(_tmpfs_pages, sizes)) + worker_files)


def read_auto_on_wifisync(path: Path) -> bytes:
    """The joint ILCE-6400 form's WiFiSync: an SMOD v2 file named WiFiSync with the auto-on flag."""
    data = path.read_bytes()
    if len(data) < 68:
        raise ValueError(f"{path} is not an SMOD v2 WiFiSync build")
    magic, version, flags = struct.unpack_from("<III", data, 0)
    name = data[12:44].split(b"\0", 1)[0]
    if magic != SMOD_MAGIC or version != 2 or name != b"WiFiSync":
        raise ValueError(f"{path} is not an SMOD v2 WiFiSync build")
    if not flags & SMOD_V2_FLAG_AUTO_ON:
        raise ValueError(
            f"{path} has flags {flags:#x} without auto-on ({SMOD_V2_FLAG_AUTO_ON:#x}); the joint SD package "
            "takes the auto-on pack of this tree's WiFiSync build (mods/wifisync/build_wsl.sh --auto-on-out)"
        )
    return data


def build_mlv2_sd_package(
    build: Path,
    *,
    target: str = "ilce_6400",
    include_arrivederci: bool = False,
    slim: bool = False,
    mods: list[Path] | None = None,
    dirs: list[Path] | None = None,
    card_out: Path | None = None,
    script_out: Path | None = None,
    wifisync_auto_on: Path | None = None,
    stop_only: bool = False,
    patch_exit: bool = False,
    install_exit: bool = False,
) -> dict[str, object]:
    """Write card/MLV2.TAR and companion/mlv2_sd_boot.sh for one build.

    wifisync_auto_on selects the joint ILCE-6400 form (MLV2_ILCE6400_FORM=joint in build_wsl.sh): the
    default bundle with its pinned assets and the small guard only, then that file as WiFiSync.mod, within
    the installer's 1 MiB cap and with room to unpack in the camera's 1 MiB /tmp_bt.

    stop_only pins the digest in the diagnostic worker of markwhat1/a6400-wifi#73 instead of the shipped one.
    It takes only the joint form, whose exact members the installer requires, and only a guard built with
    MLV2_SKIP_POKE.

    patch_exit does the same with that issue's second diagnostic worker, which installs the patches and ends.
    It takes only the shipped joint archive, byte for byte (SHIPPED_JOINT_TAR_SHA256).

    install_exit does the same with that issue's fix, the worker that installs, clears its strike and ends with
    the mods ON. It takes only that archive too: the camera tests of the fix and of the patches use one set.
    """
    norm_target = {
        "a6100": "ilce_6100",
        "a7c": "ilce_7c",
        "a7c_203": "ilce_7c_203",
        "a7m3": "ilce_7m3",
        "a7rm3a": "ilce_7rm3a",
        "zve10": "zv_e10",
    }.get(target, target)
    if norm_target not in ("ilce_6400", "ilce_6400a", "ilce_6100", "ilce_7c", "ilce_7c_203", "ilce_7m3", "ilce_7rm3a", "ilce_7rm4a", "zv_e10"):
        raise ValueError(f"Unsupported SD package target: {target!r}")
    wifisync = None
    if wifisync_auto_on is not None:
        if norm_target != "ilce_6400":
            raise ValueError("The joint form with an auto-on WiFiSync is ILCE-6400 only")
        if mods or dirs or slim:
            raise ValueError("The joint form keeps the default bundle; --mod, --dir and --slim replace it")
        wifisync = read_auto_on_wifisync(wifisync_auto_on)

    if stop_only + patch_exit + install_exit > 1:
        raise ValueError("The stop-only, patch-exit and install-exit packages exclude each other")
    if patch_exit and wifisync is None:
        raise ValueError("The patch-exit diagnostic package exists only as the joint ILCE-6400 form")
    if install_exit and wifisync is None:
        raise ValueError("The install-exit package exists only as the joint ILCE-6400 form")
    if stop_only and wifisync is None:
        raise ValueError("The stop-only diagnostic package exists only as the joint ILCE-6400 form")

    guard_path = build / "companion/mlv2_guard_compact.elf"
    if not guard_path.is_file():
        if wifisync is not None:
            raise ValueError(
                f"No {guard_path}: the joint form needs the small guard, which build_wsl.sh links against the "
                "camera's libc (MLV2_COMPACT_LIBC); the static guard does not fit /tmp_bt"
            )
        guard_path = build / "mlv2_guard_arm"
    members = {
        "guard": guard_path.read_bytes(),
        "mlv2.req": (build / "mlv2.req").read_bytes(),
        "core.bin": (build / "core.bin").read_bytes(),
    }
    if stop_only != (SKIP_POKE_MARK in members["guard"]):
        raise ValueError(
            f"{guard_path} is {'not ' if stop_only else ''}a stop-only guard (MLV2_SKIP_POKE), and this package "
            f"{'needs one' if stop_only else 'must not carry one'}"
        )
    mod_list = list(mods or [])
    dir_list = list(dirs or [])
    for mod_path in mod_list:
        if mod_path.name == "SubmenuTest.mod":
            raise ValueError("Refusing to package Unicorn-only fixture SubmenuTest.mod for camera use (E0846)")
    if mod_list or dir_list or slim:
        for mod_path in mod_list:
            members[mod_path.name] = mod_path.read_bytes()
        for dir_path in dir_list:
            for item in sorted(dir_path.iterdir()):
                if item.is_file():
                    if item.name == "SubmenuTest.mod":
                        raise ValueError("Refusing to package Unicorn-only fixture SubmenuTest.mod for camera use (E0846)")
                    members[f"{dir_path.name}/{item.name}"] = item.read_bytes()
    elif norm_target == "ilce_7rm4a":
        # No released mods for this body yet (E0828): the build's three hookless demo mods.
        for name in ("HelloA7M3.mod", "HelloAction.mod", "HelloOptions.mod"):
            members[name] = (build / name).read_bytes()
    elif norm_target in ("ilce_6400a", "ilce_6100", "ilce_7c", "ilce_7c_203", "ilce_7m3"):
        mod_dir = PROJECT_ROOT / {
            "ilce_6400a": "mods/ilce_6400a",
            "ilce_6100": "mods/ilce_6100",
            "ilce_7c": "mods/focus_bracket_a7c",
            "ilce_7c_203": "mods/ilce_7c_203",
            "ilce_7m3": "mods/ilce_7m3",
        }[norm_target]
        excluded = {"UsbStreamingTest.mod"}
        if not include_arrivederci:
            excluded.add("Arrivederci.mod")
        for mod_path in sorted(mod_dir.glob("*.mod"), key=lambda p: p.name):
            if mod_path.name in excluded:
                continue
            members[mod_path.name] = mod_path.read_bytes()
    else:
        touch = PROJECT_ROOT / "mods/menu_touch_full/MenuTouchFull.mod"
        icon = PROJECT_ROOT / (
            "artifacts/publish/mod-loader-sd/artifacts/hardware/sd-standalone-v1/"
            "boot-mod-loader/ModsTabIcon.rle"
        )
        if not icon.is_file():
            icon = PROJECT_ROOT / "mods/mods_tab_look/mods_tab_icon.rle"
        verified_assets = (
            ("MenuTouchFull.mod", touch, "128881e4e274d7aeb5865250594064d90f773ce3f8e6620fce0e1f675ee6edfa"),
            ("ModsTabIcon.rle", icon, "1690720dce59a39505284190f049425e8fcceef3c6c302288c19b3ff17ae0fc6"),
        )
        for member_name, path, expected in verified_assets:
            data = path.read_bytes()
            if hashlib.sha256(data).hexdigest() != expected:
                raise ValueError(f"Asset identity mismatch: {path}")
            members[member_name] = data
        if wifisync is not None:
            members["WiFiSync.mod"] = wifisync

    archive = io.BytesIO()
    with tarfile.open(fileobj=archive, mode="w", format=tarfile.USTAR_FORMAT) as card:
        for name, data in members.items():
            member = tarfile.TarInfo(name)
            member.size = len(data)
            member.mode = 0o600
            card.addfile(member, io.BytesIO(data))
    payload = archive.getvalue()
    if len(payload) > 4 * 1024 * 1024:
        raise ValueError("SD archive exceeds the camera reader limit")
    if wifisync is not None:
        from tools.research.a6400a_sd_boot_install import MAX_CARD_ARCHIVE

        if len(payload) > MAX_CARD_ARCHIVE:
            raise ValueError(f"Joint SD archive is {len(payload)} B; the installer takes at most {MAX_CARD_ARCHIVE} B")
        peak = tmp_bt_peak(payload)
        if peak > TMP_BT_BYTES:
            raise ValueError(
                f"Joint SD archive needs {peak} B of /tmp_bt to unpack; the camera mounts it at {TMP_BT_BYTES} B "
                f"(guard {len(members['guard'])} B, archive {len(payload)} B)"
            )

    digest = hashlib.sha256(payload).hexdigest()
    if (patch_exit or install_exit) and digest != SHIPPED_JOINT_TAR_SHA256:
        name = "patch-exit" if patch_exit else "install-exit"
        raise ValueError(
            f"The {name} package needs the shipped joint archive {SHIPPED_JOINT_TAR_SHA256}; this build's is {digest}"
        )

    if stop_only:
        sh_template = "tools/native_camera/mlv2/sd_boot_ilce6400_stop_only.sh"
    elif patch_exit:
        sh_template = "tools/native_camera/mlv2/sd_boot_ilce6400_patch_exit.sh"
    elif install_exit:
        sh_template = "tools/native_camera/mlv2/sd_boot_ilce6400_install_exit.sh"
    elif norm_target == "ilce_7rm4a":
        sh_template = "tools/native_camera/mlv2/sd_boot_ilce7rm4a.sh"
    elif norm_target == "ilce_7m3":
        sh_template = "tools/native_camera/mlv2/sd_boot_ilce7m3.sh"
    elif norm_target in ("ilce_6400a", "ilce_6100", "ilce_7c", "ilce_7c_203"):
        sh_template = "tools/native_camera/mlv2/sd_boot_ilce6400a.sh"
    else:
        sh_template = "tools/native_camera/mlv2/sd_boot_ilce6400.sh"
    body = (PROJECT_ROOT / sh_template).read_text(encoding="ascii")
    header, body = body.split("\n", 1)
    # ILCE-6400 FW 2.00 (8.2.6.0) ships BusyBox v1.13.4 which has sha1sum (no sha256sum).
    script_digest = hashlib.sha1(payload).hexdigest() if norm_target == "ilce_6400" else digest
    script_text = f"{header}\nset -- {script_digest}\n{body}"

    dest_tar = card_out if card_out is not None else (build / "card/MLV2.TAR")
    dest_sh = script_out if script_out is not None else (build / "companion/mlv2_sd_boot.sh")
    dest_tar.parent.mkdir(parents=True, exist_ok=True)
    dest_sh.parent.mkdir(parents=True, exist_ok=True)
    with dest_tar.open("wb") as output:
        output.write(payload)
    with dest_sh.open("w", encoding="ascii", newline="\n") as output:
        output.write(script_text)

    return {
        "tar_path": str(dest_tar),
        "script_path": str(dest_sh),
        "tar_bytes": len(payload),
        "tar_sha256": digest,
        "members": list(members.keys()),
    }


def main(argv: list[str] | None = None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, required=True)
    parser.add_argument(
        "--target",
        choices=("ilce_6400", "ilce_6400a", "ilce_6100", "a6100", "ilce_7c", "a7c", "ilce_7c_203", "a7c_203", "ilce_7m3", "a7m3", "ilce_7rm4a"),
        default="ilce_6400",
    )
    parser.add_argument(
        "--include-arrivederci",
        action="store_true",
        help="Explicitly bundle Arrivederci.mod into MLV2.TAR (color matrix persists in Backup.bin if powered off while ON).",
    )
    parser.add_argument(
        "--slim",
        action="store_true",
        help="Include only guard + mlv2.req + core.bin plus any explicitly listed --mod files (for fast USB iteration).",
    )
    parser.add_argument(
        "--mod",
        type=Path,
        action="append",
        default=[],
        help="Extra .mod file to include instead of the default target bundle",
    )
    parser.add_argument(
        "--dir",
        type=Path,
        action="append",
        default=[],
        help="Extra directory (e.g. sabin, grain) to include at archive root",
    )
    parser.add_argument(
        "--wifisync-auto-on",
        type=Path,
        help="Joint ILCE-6400 form: add this auto-on WiFiSync build as WiFiSync.mod beside the default bundle.",
    )
    parser.add_argument(
        "--stop-only",
        action="store_true",
        help="Diagnostic, never shipped (a6400-wifi#73): the worker that only stops and resumes im.elf.",
    )
    parser.add_argument(
        "--patch-exit",
        action="store_true",
        help="Diagnostic, never shipped (a6400-wifi#73): the shipped archive with the worker that patches and ends.",
    )
    parser.add_argument(
        "--install-exit",
        action="store_true",
        help="Fix for a6400-wifi#73: the shipped archive with the worker that installs, then ends with the mods ON.",
    )
    args = parser.parse_args(argv)
    res = build_mlv2_sd_package(
        args.build,
        target=args.target,
        include_arrivederci=args.include_arrivederci,
        slim=args.slim,
        mods=args.mod,
        dirs=args.dir,
        wifisync_auto_on=args.wifisync_auto_on,
        stop_only=args.stop_only,
        patch_exit=args.patch_exit,
        install_exit=args.install_exit,
    )
    print(
        f"Packaged MLV2.TAR ({res['tar_bytes']} B, sha256={str(res['tar_sha256'])[:12]}...) "
        f"with {len(res['members'])} entries"
    )


if __name__ == "__main__":
    main()
