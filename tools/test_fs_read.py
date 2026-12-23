"""test_fs_read.py - boot MuOS against generated FAT32 and ext2 images.

Uses tools/make_fs_images.py to build MBR-partitioned images, then drives
the shell through QMP:
  fat32: part / fatls / fatcat / long-file / subdir
  ext2 : part / ext2ls / ext2cat / subdir
"""
import os
import sys
from qmp_shell import Shell, qemu_path
import make_fs_images

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
KERNEL = os.path.join(BUILD, "kernel.elf")


def boot(image, commands, port, tag):
    log = os.path.join(BUILD, f"fsread_{tag}.log")
    args = [qemu_path(), "-kernel", KERNEL,
            "-drive", f"file={image},format=raw,if=ide",
            "-m", "256M", "-nic", "user,model=rtl8139",
            "-display", "none", "-serial", f"file:{log}",
            "-qmp", f"tcp:127.0.0.1:{port},server,nowait",
            "-no-reboot", "-no-shutdown"]
    sh = Shell(args, log, port)
    try:
        sh.start()
        if tag == "fat":
            sh.selftest()
        for cmd in commands:
            sh.run(cmd)
    finally:
        sh.close()
    return sh.text()


def main():
    fat = make_fs_images.build_fat32(os.path.join(BUILD, "fat32.img"))
    gpt = make_fs_images.build_fat32(os.path.join(BUILD, "fat32_gpt.img"),
                                     gpt=True)
    ext = make_fs_images.build_ext2(os.path.join(BUILD, "ext2.img"))

    tf = boot(fat, ["part", "fatls /", "fatcat /HELLO.TXT",
                    "fatcat /LONGFILE.TXT", "fatls /SUBDIR",
                    "fatcat /SUBDIR/INNER.TXT", "run vfs",
                    "fatwrite /NEW.TXT FAT-WRITE-OK", "fatcat /NEW.TXT",
                    "fatwrite /HELLO.TXT FAT-OVERWRITE",
                    "fatcat /HELLO.TXT",
                    "fatwrite /LongFileName.txt LONG-NAME-OK",
                    "fatcat /LongFileName.txt"], 4477, "fat")
    tfw = boot(fat, ["fatcat /NEW.TXT", "fatcat /HELLO.TXT",
                     "fatcat /LongFileName.txt", "cat /fat/VFS.TXT",
                     "fatcat /VFSDIR/A.TXT", "fatcat /VFSDIR/B.TXT",
                     "fatls /"], 4480, "fat2")
    tg = boot(gpt, ["part", "fatcat /HELLO.TXT"], 4478, "gpt")
    te = boot(ext, ["part", "ext2ls /", "ext2cat /hello.txt",
                    "ext2ls /subdir", "ext2cat /subdir/inside.txt",
                    "run vfs",
                    "ext2write /new.txt EXT2-WRITE-OK", "ext2cat /new.txt",
                    "ext2write /hello.txt EXT2-OVERWRITE",
                    "ext2cat /hello.txt"], 4479, "ext2")
    tew = boot(ext, ["ext2cat /new.txt", "ext2cat /hello.txt",
                     "cat /ext2/vfs.txt", "ext2cat /vfsdir/a.txt",
                     "ext2cat /vfsdir/b.txt", "ext2ls /"], 4481, "ext2w")

    checks = {
        "fat part table": "[part] table ok" in tf,
        "fat ls root": "D SUBDIR" in tf and "HELLO.TXT" in tf,
        "fat read": "FAT-HELLO-OK" in tf,
        "fat long name": "FAT-LONG-OK" in tf,
        "fat subdir": "FAT-SUB-OK" in tf,
        "fat markers": tf.count("[fat] ls ok") >= 2 and
                       tf.count("[fat] cat ok") >= 3,
        "fat write": "[fat] write ok" in tf and "FAT-WRITE-OK" in tf,
        "fat overwrite": "FAT-OVERWRITE" in tf,
        "fat long create": "LONG-NAME-OK" in tf and "LongFileName.txt" in tf,
        "fat persist": "FAT-WRITE-OK" in tfw and "FAT-OVERWRITE" in tfw,
        "fat long persist": "LONG-NAME-OK" in tfw,
        "fat delete persist": tfw.count("[fat] cat fail") >= 2,
        "fat dir cleanup persist": "VFSD2" not in tfw and "VFSD3" not in tfw,
        "gpt partition": "GPT" in tg and "[part] table ok" in tg,
        "gpt fat read": "FAT-HELLO-OK" in tg,
        "ext2 part table": "[part] table ok" in te,
        "ext2 ls root": "hello.txt" in te and "subdir" in te,
        "ext2 read": "EXT2-READ-OK" in te,
        "ext2 subdir": "EXT2-SUB-OK" in te,
        "ext2 markers": te.count("[ext2] ls ok") >= 2 and
                        te.count("[ext2] cat ok") >= 4,
        "ext2 write": "[ext2] write ok" in te and "EXT2-WRITE-OK" in te,
        "ext2 overwrite": "EXT2-OVERWRITE" in te,
        "ext2 persist": "EXT2-WRITE-OK" in tew and "EXT2-OVERWRITE" in tew,
        "ext2 delete persist": tew.count("[ext2] cat fail") >= 2,
        "ext2 dir cleanup persist": "VFSD2" not in tew and "VFSD3" not in tew,
        "vfs fat open/read": "VFS-FAT-OK" in tf and "VFS-OK" in tf,
        "vfs fat write": "VFS-WRITE-OK" in tf,
        "vfs fat persist": "VFS-WRITE-OK" in tfw,
        "vfs fat getdents": "VFS-LIST-OK" in tf,
        "vfs fat mkdir/rename/unlink": "VFS-MKDIR-OK" in tf and
                                       "VFS-RENAME-OK" in tf and
                                       "VFS-UNLINK-OK" in tf and
                                       "VFS-DIRRENAME-OK" in tf and
                                       "VFS-RMDIR-OK" in tf and
                                       "VFS-RMDIR-NONEMPTY-OK" in tf,
        "vfs ext2 open/read": "VFS-EXT2-OK" in te and "VFS-OK" in te,
        "vfs ext2 big file": "EXT2-BIG-OK" in te,
        "vfs ext2 big write": "VFS-BIGWRITE-OK" in te,
        "vfs ext2 write": "VFS-WRITE-OK" in te,
        "vfs ext2 persist": "VFS-WRITE-OK" in tew,
        "vfs ext2 getdents": "VFS-LIST-OK" in te,
        "vfs ext2 mkdir/rename/unlink": "VFS-MKDIR-OK" in te and
                                        "VFS-RENAME-OK" in te and
                                        "VFS-UNLINK-OK" in te and
                                        "VFS-DIRRENAME-OK" in te and
                                        "VFS-RMDIR-OK" in te and
                                        "VFS-RMDIR-NONEMPTY-OK" in te,
        "tcp reorder selftest": "TCP-REORDER-OK" in tf,
        "tcp wscale selftest": "TCP-WSCALE-OK" in tf,
        "tcp fastretx selftest": "TCP-FASTRETX-OK" in tf,
    }
    for k, v in checks.items():
        print(f"{k}: {v}")
    print("RESULT:", "PASS" if all(checks.values()) else "FAIL")
    return 0 if all(checks.values()) else 1


if __name__ == "__main__":
    sys.exit(main())
