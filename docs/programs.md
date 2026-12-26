# Programs that work

What was tried with PocketNT, and how each program gets there. Every program in the first two tables has a smoke test that runs on
a Pixel 10 Pro ([scripts/test_apps.sh](../scripts/test_apps.sh)): one with windows has to show them and stay without a
fault, one for the console has to do some work of its kind and print the right thing. That is a beginning, and no promise that
everything in a program works. [Tell us](https://github.com/everettjf/PocketNT/issues/new/choose) of what you tried, whether it works or not.

Last tested with PocketNT 0.1.7 and Windows 11 26H2 (English).

## With windows

| Program | Version | What to get |
| --- | --- | --- |
| [7-Zip](https://www.7-zip.org/) | 26.06 | the ARM64 installer |
| [Notepad++](https://notepad-plus-plus.org/) | 8.9.9.1 | the ARM64 zip |
| [PuTTY](https://www.chiark.greenend.org.uk/~sgtatham/putty/) | 0.85 | the ARM64 `putty.exe` or MSI |
| [WinMerge](https://winmerge.org/) | 2.16.60.2 | the ARM64 zip. The installer is an x86 program |
| [SumatraPDF](https://www.sumatrapdfreader.org/) | 3.6.1 | the ARM64 installer or zip |
| [VLC](https://www.videolan.org/) | 3.0.24 | the ARM64 7z, with 7-Zip. The installer is an x86 program |
| [Visual Studio Code](https://code.visualstudio.com/) | 1.151.1 | the ARM64 zip. The installer is an x86 program |
| [Paint.NET](https://www.getpaint.net/) | 5.2.1 | the portable ARM64 zip. Brings its own .NET |
| [HandBrake](https://handbrake.fr/) | 1.12.0 | the ARM64 zip. Needs [.NET 10](#net) |
| [Firefox](https://www.mozilla.org/firefox/) | 162.0.2 | the ARM64 installer, with 7-Zip. See [below](#firefox). Windows' H.264 decoder does not run in it |
| [LibreOffice](https://www.libreoffice.org/) | 26.8.4 | the ARM64 MSI. Takes about 15 minutes to install |
| Microsoft Edge | 158 | comes with Windows |

## For the console

| Program | What to get | Tested |
| --- | --- | --- |
| [Git](https://git-scm.com/) 2.56.1.2 | MinGit, the ARM64 zip | a repository with a commit; a clone over HTTPS |
| [Node.js](https://nodejs.org/) and npm 26.15.1 | the ARM64 zip | a web server that asks itself, a child process, `npm install` |
| [Python](https://www.python.org/) 3.15.3 | the embeddable ARM64 zip | SQLite, a child process |
| [PowerShell](https://github.com/PowerShell/PowerShell) 7.7.1 | the ARM64 zip | a parallel loop, JSON. Brings its own .NET |
| [Neovim](https://neovim.io/) 0.13.0 | the ARM64 MSI | edits a file with a command and with Lua. Needs [`vcruntime140.dll`](#visual-c-libraries) |
| [Edit](https://github.com/microsoft/edit) 2.1.0 | the ARM64 zip | its version |
| [ImageMagick](https://imagemagick.org/) 7.1.2-39 | the portable ARM64 7z, with 7-Zip | makes and reads a picture. Needs [`vcomp140.dll`](#visual-c-libraries) |
| 7-Zip 26.06 | see above | packs and unpacks |

## What to know

### Installers

PocketNT runs ARM64 programs only. **The installer of an ARM64 program is often an x86 program**, which ends with *is not a valid
Win32 application* or does nothing. Then look for:

- an **MSI**, such as LibreOffice's, Neovim's and PuTTY's: open it as usual;
- a **zip or 7z**, often called *portable*: unpack it into `C:\Program Files`, with the folder windows or 7-Zip.

7-Zip also opens many installers. A program that was unpacked has no entry in Start: use *Show more options* → *Send to* →
*Desktop (create shortcut)* on its `.exe`.

### Firefox

The download is an ARM64 program with an x86 installer inside. Open it with 7-Zip (*Open archive*), copy the folder `core` to
`C:\Program Files`, and call it `Mozilla Firefox`.

### .NET

A program for .NET that does not bring it asks for it. Microsoft's installers are x86 programs, the zip files are not: get the
*Binaries* for *Arm64* of the .NET Desktop Runtime **and** of the .NET Runtime from
[Microsoft](https://dotnet.microsoft.com/download/dotnet), and unpack both into `C:\Program Files\dotnet`. .NET Framework 4.8 comes with
Windows.

### Visual C++ libraries

The installer of Microsoft's Visual C++ libraries for ARM64 is an x86 program too. Most programs bring the files, and
**LibreOffice's MSI installs them for all programs**. Otherwise copy `vcruntime140.dll` from Python's zip to the folder of the program that asks
for it.

ImageMagick also needs a current `vcomp140.dll`: 14.44 works, with the 14.16 that comes with WinMerge it hangs or crashes. A PC with Windows on Arm and
these libraries has it in `C:\Windows\System32`.

## Do not work

| Program | Why |
| --- | --- |
| Anything for x86 or x64 only | by design, see the [roadmap](roadmap.md) |
| Settings, the Store and other packaged apps | need Windows' package platform and XAML, which come [later](roadmap.md#later) |
| Remote Desktop Connection | it asks for the password in a window made with XAML |
| Programs with a driver, such as virtual machines and some VPNs | drivers run in Windows' kernel, and there is none |
