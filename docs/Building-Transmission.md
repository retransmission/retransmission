## Getting the Source ##
The source code for both official and nightly releases can be found on our [download page](https://retransmission.org/download/).

## On macOS ##
While the prerequisites for running the app are:
 * macOS 12.0 or newer

The actual software prerequisites for building the app are based on GitHub Actions [macos-15](https://github.com/actions/runner-images/blob/main/images/macos/macos-15-arm64-Readme.md):
 * macOS 15.7 or newer
 * Xcode 16.4 or newer

Building the project on Mac requires the source to be retrieved from GitHub. Pre-packaged source code will not compile.
```bash
git clone --recurse-submodules https://github.com/retransmission/retransmission Retransmission
```

If building from source is too daunting for you, check out the [nightly builds](https://build.retransmission.org/).
(Note: These are untested snapshots. Use them with care.)

### Building the native app with Xcode ###
Xcode builds the core library and its dependencies with CMake 3.30 or newer and Ninja.
Install both tools before opening the project.

```bash
brew install cmake ninja
```

- Open Transmission.xcodeproj
- Run the Transmission scheme

### Building the native app with CMake ###
Build the app:
```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build -t retransmission-mac
open ./build/macosx/App/Retransmission.app
```

### Building CLI Tools and Daemons on macOS ###
Use CMake to build command-line utilities:

```bash
# Build daemon and utils (enabled by default in CMake)
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build -t retransmission-daemon retransmission-remote retransmission-create retransmission-edit retransmission-show

# To build the legacy retransmission-cli, ensure it's enabled:
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DENABLE_CLI=ON
cmake --build build -t retransmission-cli
```

### Building the GTK app with CMake ###
Install GTK and build the app:
```bash
brew install gtk4 gtkmm4
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DENABLE_GTK=ON -DENABLE_MAC=OFF
cmake --build build -t retransmission-gtk
./build/gtk/retransmission-gtk
```

### Building the QT app with CMake ###
Install QT and build the app:
```bash
brew install qt
brew services start dbus
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DENABLE_QT=ON -DENABLE_MAC=OFF
cmake --build build -t retransmission-qt
./build/qt/retransmission-qt
```

## On Unix ##
### Prerequisites ###

#### Debian 13 / Trixie ####
On Debian, you can build Retransmission with a few dependencies on top of a base installation.

For building retransmission-daemon you will need basic dependencies:
```bash
$ sudo apt install build-essential cmake git libcurl4-openssl-dev zlib1g-dev
```
These packages are not mandatory for a working binary. Retransmission brings its own libraries if they aren't installed, except for `libsystemd-dev`.
```bash
$ sudo apt install libevent-dev libminiupnpc-dev libnatpmp-dev libsystemd-dev
```

You likely want to install Retransmission as a native GUI application.
There are two options, GTK and Qt.

GTK 3 client, which needs Python 3.9 or later to build:
```bash
$ sudo apt install gettext libgtkmm-3.0-dev python3
```
GTK 4 client:
```bash
$ sudo apt install gettext libgtkmm-4.0-dev
```
Qt5 client:
```bash
$ sudo apt install libqt5svg5-dev qttools5-dev
```
Qt6 client:
```bash
$ sudo apt install qt6-svg-dev qt6-tools-dev
```

Then you can begin [building.](#building-retransmission-from-git-first-time)

#### Debian 12 / Bookworm ####
On Debian, you can build Retransmission with a few dependencies on top of a base installation.

For building retransmission-daemon you will need basic dependencies:
```bash
$ sudo apt install build-essential cmake git libcurl4-openssl-dev libssl-dev zlib1g-dev
```
These packages are not mandatory for a working binary. Retransmission brings its own libraries if they aren't installed, except for `libsystemd-dev`.
```bash
$ sudo apt install libevent-dev libminiupnpc-dev libnatpmp-dev libpsl-dev libsystemd-dev
```

You likely want to install Retransmission as a native GUI application.
There are two options, GTK and Qt.

GTK 3 client, which needs Python 3.9 or later to build:
```bash
$ sudo apt install gettext libgtkmm-3.0-dev python3
```

Qt5 client:
```bash
$ sudo apt install libqt5svg5-dev qttools5-dev
```
Qt6 client:
```bash
$ sudo apt install qt6-svg-dev qt6-tools-dev
```

Then you can begin [building.](#building-retransmission-from-git-first-time)

#### Ubuntu ####
On Ubuntu, you can install the required development tools for GTK with this command:

```bash
$ sudo apt-get install build-essential automake autoconf libtool pkg-config intltool libcurl4-openssl-dev libglib2.0-dev libevent-dev libminiupnpc-dev libgtk-3-dev libappindicator3-dev libssl-dev python3 zlib1g-dev
```

Then you can begin [building.](#building-retransmission-from-git-first-time)

### Building Retransmission from Git (first time) ###
```bash
$ git clone --recurse-submodules https://github.com/retransmission/retransmission Retransmission
$ cd Retransmission
# Use -DCMAKE_BUILD_TYPE=RelWithDebInfo to build optimized binary with debug information. (preferred)
# Use -DCMAKE_BUILD_TYPE=Release to build full optimized binary.
$ cmake -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
$ cd build
$ cmake --build .
$ sudo cmake --install .
```

### Building Retransmission from Git (updating) ###
```bash
$ cd Retransmission/build
$ cmake --build . -t clean
$ git submodule foreach --recursive git clean -xfd
$ git pull --rebase --prune
$ git submodule update --init --recursive
$ cmake --build .
$ sudo cmake --install .
```

## On Windows ##

### Prerequisites ###
You need the following installed:

* [Visual Studio 2019 or greater](https://visualstudio.microsoft.com/downloads/) (the Community Edition is sufficient)
    * install the "Desktop Development with C++" workload
    * install the ATL and MFC components (only needed by the Qt client)
* [CMake](https://cmake.org/download/) (choose to add CMake to your path)
* [Git for Windows](https://git-scm.com/download/win)
* [Vcpkg](https://github.com/microsoft/vcpkg#quick-start-windows)
* [Python](https://python.org/downloads)


### Install dependencies through vcpkg ###

Vcpkg will install x86 libraries by default. To install x64 add the `--triplet=x64-windows` flag at the end of the commands below.

Common dependencies:
```bat
vcpkg install curl zlib openssl
```

Additional dependencies for the Qt client:
```bat
vcpkg install qtactiveqt qtsvg qttools
```

### Get Retransmission source ###
```bat
git clone https://github.com/retransmission/retransmission
cd retransmission
git submodule update --init --recursive
```

### Configure CMake and build the project ###

To configure which components are built use the flags below.
Each option can be set to `ON`/`OFF`/`AUTO`, values shown below are the defaults.
* `-DENABLE_DAEMON=ON` - build the Retransmission daemon
* `-DENABLE_QT=AUTO` - build the Qt client
* `-DENABLE_UTILS=ON` - build retransmission-remote, retransmission-create, retransmission-edit and retransmission-show cli tools
* `-DENABLE_CLI=OFF` - build the cli client

Other options:
* `-DUSE_QT_VERSION=6` - `5`/`6`/`AUTO` choose Qt version to build with

```bat
cmake -B build -DCMAKE_TOOLCHAIN_FILE="<path-to-vcpkg>\scripts\buildsystems\vcpkg.cmake" <flags-from-above> <other-cmake-configurations>
```

To build the project run:
```bat
cmake --build build
```

## Notes for packagers ##
* The systemd service runs as the user `retransmission`, which the package needs to create.
* `-DINSTALL_TRANSMISSION_SYMLINKS=ON` also installs each program and its man page under Transmission's name for it, e.g. `transmission-daemon`. It's off by default because the symlinks conflict with Transmission's own packages. It isn't available on Windows.
