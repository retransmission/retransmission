## About

Retransmission is a fast, easy, and free BitTorrent client. It comes in several flavors:
  * A native macOS GUI application
  * GTK+ and Qt GUI applications for Linux, BSD, etc.
  * A Qt-based Windows-compatible GUI application
  * A headless daemon for servers and routers
  * A web UI for remote controlling any of the above
  
Visit https://retransmission.org/ for more information.

## Documentation

The [documentation index](docs/README.md) covers using Retransmission, running a server,
developing clients, integrating with the RPC API and maintaining releases.
Contributions to the documentation are welcome.

## Command line interface notes

Retransmission is fully supported in retransmission-remote, the preferred cli client.

Three standalone tools to examine, create, and edit .torrent files exist: retransmission-show, retransmission-create, and retransmission-edit, respectively.

Prior to development of retransmission-remote, the standalone client retransmission-cli was created. Limited to a single torrent at a time, retransmission-cli is deprecated and exists primarily to support older hardware dependent upon it. In almost all instances, retransmission-remote should be used instead.

Different distributions may choose to package any or all of these tools in one or more separate packages.

## Building

For the native macOS app, follow the [Xcode build instructions](docs/Building-Transmission.md#on-macos).
For other targets, check the [build prerequisites](docs/Building-Transmission.md) before running the CMake commands below.

### Building a Retransmission release from the command line

```bash
$ tar xf retransmission-4.2.0.tar.xz
$ cd retransmission-4.2.0
# Use -DCMAKE_BUILD_TYPE=RelWithDebInfo to build optimized binary with debug information. (preferred)
# Use -DCMAKE_BUILD_TYPE=Release to build full optimized binary.
$ cmake -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
$ cd build
$ cmake --build .
$ sudo cmake --install .
```

### Building Retransmission from the nightly builds

Download the dated `retransmission-*-nightly.*.tar.xz` archive from the
[nightly release](https://github.com/retransmission/retransmission/releases/tag/nightly).
Follow the steps above using the downloaded filename and extracted directory.

If you're new to building programs from source code, this is typically easier than building from Git.

### Building Retransmission from Git (first time)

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

### Building Retransmission from Git (updating)

```bash
$ cd Retransmission/build
$ cmake --build . -t clean
$ git submodule foreach --recursive git clean -xfd
$ git pull --rebase --prune
$ git submodule update --init --recursive
$ cmake --build .
$ sudo cmake --install .
```

## Contributing

### Code Style

You would want to setup your editor to make use of the .clang-format file located in the root of this repository and the Biome configuration in web/biome.jsonc.

If for some reason you are unwilling or unable to do so, there is a shell script which you can use: `./code_style.sh`

### Translations

See [language translations](docs/Translating.md).

## Sponsors

<table>
 <tbody>
  <tr>
   <td align="center"><img alt="[MacStadium]" src="https://uploads-ssl.webflow.com/5ac3c046c82724970fc60918/5c019d917bba312af7553b49_MacStadium-developerlogo.png" height="30"/></td>
   <td>macOS CI builds are running on a M1 Mac Mini provided by <a href="https://www.macstadium.com/company/opensource">MacStadium</a></td>
  </tr>
  <tr>
   <td align="center"><img alt="[SignPath]" src="https://avatars.githubusercontent.com/u/34448643" height="30"/></td>
   <td>Free code signing on Windows provided by <a href="https://signpath.io/?utm_source=foundation&utm_medium=github&utm_campaign=transmission">SignPath.io</a>, certificate by <a href="https://signpath.org/?utm_source=foundation&utm_medium=github&utm_campaign=transmission">SignPath Foundation</a></td>
  </tr>
 </tbody>
</table>
