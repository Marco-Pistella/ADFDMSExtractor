# ADFDMSExtractor

Command-line extractor for **Amiga ADF disk images** and **DMS (DiskMasher) archives**.
It lists, tests and extracts the files of the disk, repairs what can be repaired in damaged disks and archives, opens encrypted DMS archives without asking for the password, can search the
free blocks for deleted or partial files, and creates **the same file names in every environment**.

Source code and project: <https://github.com/Marco-Pistella/ADFDMSExtractor> (MIT license). The changes of every version are in [CHANGELOG.txt](CHANGELOG.txt).

## Usage

```
ADFDMSExtractor x <archive_dms|image_adf> [-o <dir>] [-r] [-l <logfile>]                        extract every file, with its full path
ADFDMSExtractor e <archive_dms|image_adf> <path_in_the_archive> [-o <dir>] [-r] [-l <logfile>]  extract one file (or directory)
ADFDMSExtractor l <archive_dms|image_adf> [-r] [-l <logfile>]                                   list the content
ADFDMSExtractor t <archive_dms|image_adf> [-r] [-l <logfile>]                                   test the content (CRC-32 of every file)
```

- `-o <dir>`: directory for the extracted files (created if missing); default is the current directory.
- `-r`, `--rescue`: also search the blocks that the file system does not use for deleted, damaged or partial files, and put what is found in the folder `_RESCUE` of the disk (listed, tested and extracted like any other file). A deleted file whose header is still there keeps its name; any other file is called `_<block>.<type>` (`_00881.iff`, `_01234.anim`, `_01567`). Without `-r` nothing is searched.
- `-l <logfile>`: also write everything shown on the screen to a file, every line with date and time (appended; a file that exists, is not empty and is not a log of this program, or cannot be read, is refused).
- At the end of every command the names that differ from the Amiga names are listed (screen and log), for example `Caf\xE8.txt  ->  Cafe.txt  (characters replaced)`; non-ASCII bytes of the Amiga names are shown as `\xHH`.
- While a damaged archive is repaired, a `.` is shown for every second of calculation.

Everything is written to the standard output, so one redirection keeps the whole process:

```
ADFDMSExtractor x game.dms > extract.log
ADFDMSExtractor e game.dms S/Startup-Sequence
```

| Exit code | Meaning |
|-----------|---------|
| 0 | all read and written without any problem |
| 1 | finished, but the disk or archive is damaged |
| 2 | wrong command line |
| 3 | input cannot be opened or is not a disk |
| 4 | item not found (`e`) |
| 5 | write error (an item, or the log file) |
| 6 | not enough memory |
| 7 | items skipped because of a limit of the program (path of more than about 4000 characters, directories nested more than 64 levels) |

## Features

- DMS archives: all modes (NOCOMP, SIMPLE, QUICK, MEDIUM, DEEP, HEAVY1, HEAVY2), double density and high density disks.
- Encrypted DMS archives are opened without the password: the DMS "encryption" is a 16-bit key, and the program finds it from the data (up to 65536 keys are tried against the checksum of the first disk track), shows it (`decryption key 0x2A5F found`) and says when the choice is not certain. It finds the key, not the text of the password.
- Damaged DMS archives: damaged headers and tracks are repaired where the checksums allow it (a wrong, lost or extra byte; a few wrong bits), limited by the number of trials, not by time: same result on every machine. A one-byte repair in NOCOMP/SIMPLE (replaced, lost or extra byte) is applied only if exactly one candidate fits; a track whose checksum is right but whose CRC is wrong is reported as not verified. Every track is reported as right, repaired, not verified, best effort, lost or absent.
- ADF images: OFS and FFS (also with directory cache), double density (880 KB) and high density (1760 KB), damaged or missing root block, custom bootblocks, wrong file sizes, unreadable blocks, extension blocks that are checked to belong to their file.
- Not supported: the long file name file system of AmigaOS 3.2 (DOS\6, DOS\7: recognized from its markers and refused with a message), DMS archives that hold files and not a disk image (disk type 7: refused with a message) and hard/soft links (not listed).
- Files that the directory tree does not reach are recovered into `_RECOVERED`; `_RECOVERY_REPORT.txt` says what was found and repaired.
- Rescue (option `-r`): of the T blocks of a disk, the N that files and structures use are left alone and the other T-N are searched for deleted, damaged or partial files, on an ADF and on the image of a DMS archive, OFS and FFS: deleted files whose header survives (with their name), OFS data blocks without a header, and files that their content shows (IFF with its chunks checked, Amiga executables, LHA archives, ProTracker modules, PNG images, text). They go to `_RESCUE` with the state `found`, `incomplete` or `unverified` and never change the exit code. The allocation bitmap tells a deleted file from a lost one, and the quality of the DMS tracks is respected: the blocks of a lost track are missing data, not free blocks. An image without an Amiga DOS file system is searched as it is.
- The quality of the DMS tracks is respected: the files of the disk, of `_RECOVERED` and of `_RESCUE` that use a track that is lost or not in the archive are incomplete (the zeros are missing data), and the ones that use a track that is not verified are `unverified`.
- The unpacked disk image of a DMS archive is available as `<name>.adf` (`e` command).
- Portable names: ASCII only, at most 30 characters (the limit of OFS and classic FFS, suffixes included), device names and invalid characters handled, `~2`, `~3`, ... for names that clash. The names are identical on DOS, OS/2, Windows, Linux, macOS and AmigaOS when the destination directory is empty.
- Nothing already on disk is overwritten (files are created exclusively, links and Windows reparse points inside the destination directory are never followed, on AmigaOS an existing directory is not reused): a taken name gets a `~N` suffix. The directory given with `-o` is the exception: it can be a link.
- Amiga date and time are set on the extracted files (on AmigaOS with dos.library).
- The reading engine comes from ADFDMSView 2.4.3 (<https://github.com/Marco-Pistella/ADFDMSView>), with the changes listed in `CHANGELOG.txt`.

See [ADFDMSExtractor.txt](ADFDMSExtractor.txt) for the complete description, the naming rules and the build commands.

## Building

One source file in C89 style (it builds without warnings with `gcc -std=c89 -pedantic`), no dependencies. It has been built and tested with all the compilers and for all the targets of this table.

| Target | Compiler |
|--------|----------|
| DOS32, OS/2, Win32 | Open Watcom C (`wcl386 -bt=dos -l=dos32a -ox -k262144 ADFDMSExtractor.c`) |
| Win32, Win64, Linux x86/x64/ARM32/ARM64, macOS x64/ARM64, AmigaOS m68k/PowerPC | GCC, Clang (`gcc -std=c89 -O2 -o ADFDMSExtractor ADFDMSExtractor.c`) |
| Win ARM64 | Clang |
| Win32, Win64, Win ARM64 | MSVC (`cl /O2 /W3 ADFDMSExtractor.c`) |

## License

MIT. See the file [LICENSE](LICENSE) and the header of `ADFDMSExtractor.c`.
