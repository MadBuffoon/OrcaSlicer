# Windows build guide for this fork

This is a short, plain-language guide for building this Snapmaker Orca fork on Windows with Visual Studio 2022. Use the repo script `build_release_vs2022.bat`. Do not use the Visual Studio 2019 script unless you are on VS 2019.

## What to install

1. **Visual Studio 2022** (Community, Professional, or Build Tools).
   In the installer, select **Desktop development with C++** and make sure these are included:
   - MSVC v143 x64/x86 build tools
   - Windows 10 or Windows 11 SDK
   - C++ CMake tools for Windows
   - C++ core desktop features
2. **CMake 3.31.x**. The project expects 3.31.x on Windows. Newer CMake 4.x is not the supported version here.
3. **Git** and **Git LFS**.
4. **Strawberry Perl**. Put `C:\Strawberry\perl\bin` ahead of any other Perl on PATH.
5. **Python 3**, used by `scripts/packaging/stage_connect_bundle.py` during the slicer configure step.

After cloning:

```bat
git lfs pull
```

Check tools:

```bat
cmake --version
python --version
perl --version
```

`cmake --version` should report 3.31.x. If it does not, another CMake is earlier on PATH.

## Build commands

Open **x64 Native Tools Command Prompt for VS 2022**, then `cd` to the repo root.

First full build (dependencies, then the app):

```bat
build_release_vs2022.bat
```

Dependencies only:

```bat
build_release_vs2022.bat deps
```

App only, after dependencies are already built:

```bat
build_release_vs2022.bat slicer
```

Debug build:

```bat
build_release_vs2022.bat debug
```

## Expected time

On a typical Windows PC:

- First dependency build: often **1 to 2 hours**
- First slicer build: often **30 to 90 minutes**
- Later slicer-only rebuilds: much shorter, often **10 to 30 minutes**

A full first build can take a couple of hours. Leave it running.

## Where the exe ends up

The VS 2022 script installs a Release build here:

```text
build\Snapmaker_Orca\Snapmaker_Orca.exe
```

The Visual Studio solution is:

```text
build\Snapmaker_Orca.sln
```

or, depending on the generated project name:

```text
build\OrcaSlicer.sln
```

If the build fails, delete `build\` and `deps\build\` and run the script again.

## After this fork's AI Control API is built

The API stays off until you enable it in Preferences. See [AI-Control-API.md](AI-Control-API.md).
