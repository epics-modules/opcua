(build-open62541)=
# *Option A:* open62541 Client SDK

The open62541 Client SDK option was added later
(first released in 2024).
open62541 is a free open-source project.
Its client library is not as complete as the UASDK,
and its API has changed between release series -
the Device Support handles these differences
for all supported series (see below).

## Status

This option has become a full alternative to the UASDK option.
An increasing number of Device Support users have switched to it,
and it is getting more and more hours of production use.

All supported open62541 release series
are built and tested by the continuous integration
(on Linux and Windows, see below),
including the end-to-end test suite
that checks connection handling, data access and OPC UA security
against a test server.
Limitations of this option are listed under
[Known issues](known-issues-open62541) below.

Please contact the authors
[Dirk Zimoch](mailto:dirk.zimoch@psi.ch) and
[Ralph Lange](mailto:ralph.lange@gmx.de) for details.

## Prerequisites

* [open62541](https://www.open62541.org/) SDK / C library
  (the v1.2, v1.3, v1.4 and v1.5 series are supported;
  the v1.3, v1.4 and v1.5 series are tested on Linux and Windows,
  v1.2 on Linux only.
  Their system packages should also work.)

* Cmake (3.x) if you're building open62541 from sources.

* For OPC UA security support (authentication/encryption),
  we suggest using the openssl plugin for open62541.
  For that to work,
  you need openssl on your system -
  both when compiling the client library
  and when generating any binaries (IOCs).
  On Linux, the name of the package you have to install
  depends on the distribution:
  development packages are called `openssl-devel` on RedHat/CentOS/Fedora
  and `libssl-dev` on Debian/Ubuntu,
  runtime packages are called `openssl` on RedHat/CentOS/Fedora
  and `libssl` on Debian/Ubuntu, respectively.
  See below for Windows instructions.
  In your `CONFIG_SITE.local` file (see below),
  enable the OPC UA Security option.

* For support of structured data types and enumerations,
  the Device Support uses the libxml2 XML parser
  to read the type dictionaries from the server.
  You need libxml2 on your system -
  both when compiling the Device Support module
  and when generating any binaries (IOCs).
  On Linux, the development package is called
  `libxml2-devel` on RedHat/CentOS/Fedora
  and `libxml2-dev` on Debian/Ubuntu,
  the runtime package is called `libxml2`.
  See below for Windows instructions.
  In your `CONFIG_SITE.local` file (see below),
  enable the XML parser option.

## Building Open62541

:::{Note}
The open62541 project is focused on the server implementation of OPC UA.
The client functionality is fully supported, complete and usable,
but it does not get the attention that the server parts get.
:::

:::{caution}
Do *not* use the download link on the open62541 web site.
Use their GitHub Release Page instead.
:::

## On Linux

### Using the Linux Install Script

You can use the script `devOpcuaSup/open62541/install_open62541.sh`
to automate the build of the open62541 library.
The script will:

1. Download the `open62541` source code
   (the version can be given as argument, e.g. `./install_open62541.sh 1.4.16`;
   without argument, a default version is used)
2. Build `open62541` as a static library with security support
   and install it into `devOpcuaSup/open62541/lib-open62541`
3. Create the corresponding `configure/CONFIG_SITE.local` configuration
   (an existing file is saved as `CONFIG_SITE.local.bak`;
   earlier backups are kept)

**Please note**: This requires `curl`, `cmake`
and the `openssl-devel`/`libssl-dev` library to be present.
For support of structures also `libxml2-devel` / `libxml2-dev` is required;
if it is not found, the script configures the module without structure support.

### Manual Installation on Linux

* Unpack the open62541 distribution.
  Create a build directory on the top level and `cd` into it.
  We'll go with the usual convention of calling it `build` .

* The cmake build of Open62541 creates a static library by default.
  This type of library is needed
  for the EMBED type of Device Support build (see below).

  To create shared libraries, build the Open62541 library
  setting the cmake option `BUILD_SHARED_LIBS=ON`.

  ```Shell
  cmake .. -DBUILD_SHARED_LIBS=ON [...]
  ```

  You can create both types
  by running two builds with different configurations
  in the same build directory.
  Remove the CMakeCache between the builds to get clean configurations.

* Open62541 supports multiple low-level libraries
  to implement OPC UA Security.
  The most widely used option
  (that also keeps things simple by staying in line with the UA SDK client)
  is based on openssl.
  We suggest to select that
  by setting the cmake option `UA_ENABLE_ENCRYPTION=OPENSSL`.

* Given all the above, for a Linux build,
  a reasonable option setting would be:

  ```shell
  cmake .. -DBUILD_SHARED_LIBS=ON \
           -DCMAKE_BUILD_TYPE=RelWithDebInfo \
           -DUA_ENABLE_ENCRYPTION=OPENSSL
  ```

  to create a shared library, and

  ```shell
  cmake .. -DBUILD_SHARED_LIBS=OFF \
           -DCMAKE_BUILD_TYPE=RelWithDebInfo \
           -DCMAKE_INTERPROCEDURAL_OPTIMIZATION=OFF \
           -DUA_ENABLE_ENCRYPTION=OPENSSL
  ```

  to create the static variant.

  There are a lot of other options available,
  but most of them affect only the server part
  and are not relevant for use of the client.

  For Open62541 version 1.2,
  set `UA_ENABLE_ENCRYPTION_OPENSSL=ON`
  instead of the OPENSSL setting shown above.
  You may also have to explicitly set the open62541 version string
  in file `CMakeLists.txt`,
  as the auto-detection doesn't work when you're not working under git.

* The default installation location is below `/usr/local`.
  Normally, this is a system location,
  so that the deploy mode setting (see below) would be `SYSTEM`.
  If you want to install into a different location,
  set the option `CMAKE_INSTALL_PREFIX=/other/location`.
  In that case,
  the deploy mode setting (see below) would be `PROVIDED`
  and the library location needs to be set.
  The same is true
  if you want to use the Open62541 library
  in its build location (not recommended).
  The library location (set in `CONFIG_SITE.local`)
  would be `$(OPEN62541)/build/bin` or `$(OPEN62541)/build/bin/Release`
  or something different,
  depending on your installation, OS and choice of build directory name.

* After running `cmake`, run `make` followed by `make install`.
  Installation into a system location will need root permission.

## On Windows

See the EPICS [Windows Installation How-To][windows-howto]
for an overview and introduction to the different compilation options
under Windows.

### Using MSYS2/MinGW

* Install the necessary tools and dependencies
  using the `pacman` system package manager.
  The Device Support is tested
  in the MSYS2 `UCRT64` environment.
  There, you will need `mingw-w64-ucrt-x86_64-toolchain`,
  `mingw-w64-ucrt-x86_64-cmake`,
  `mingw-w64-ucrt-x86_64-libxml2`
  and `mingw-w64-ucrt-x86_64-openssl`.
  (In the older `MINGW64` environment,
  the package names start with `mingw-w64-x86_64-`.)

* The open62541 v1.3 series does not build with OpenSSL 4,
  which MSYS2 provides since late 2026.
  To build v1.3, install an OpenSSL 3 package separately
  and point cmake to it
  by adding `-DOPENSSL_ROOT_DIR=/path/to/openssl3` to the options below.
  The open62541 v1.4 and v1.5 series are not affected.

* The Linux install script `devOpcuaSup/open62541/install_open62541.sh`
  (see above) also works in an MSYS2 shell (`UCRT64` or `MINGW64`).
  It additionally sets `MSYSTEM_PREFIX` in the `CONFIG_SITE.local`
  it creates.
  Alternatively, build the library manually as described below.

* Unpack the open62541 distribution.
  Create a build directory on the top level and `cd` into it.
  We'll go with the usual convention of calling it `build` .

* A reasonable option setting for running `cmake`
  would look similar to the Linux variant:

  ```shell
  cmake .. -G "MinGW Makefiles" \
           -DBUILD_SHARED_LIBS=ON \
           -DCMAKE_BUILD_TYPE=RelWithDebInfo \
           -DUA_ENABLE_ENCRYPTION=OPENSSL
  ```

* Run `mingw32-make` followed by `mingw32-make install`.

### Using MSVC

* Get the necessary prerequisites and install them:
  Python version 3 can be found [here][python].
  `libml2` and `iconv` binaries for Windows
  can be found [here][libxml2-mhils]
  or [here][libxml2-xmlsoft].
  Install them in an appropriate location.
  You might have to rename `.dll.a` DLL export stubs
  to `.lib` to work properly with the EPICS build system.
  `openssl` can be found [here][openssl.slpro] (use version 3.6.x).
  The installer makes sure
  that MSVC finds it (without explicit configuration).

#### Using the Windows Install Script

You can use the script `devOpcuaSup/open62541/install_open62541.ps1`
to automate the build of the open62541 library.
The script will:

1. Download the `open62541` source code
   (the version can be given as argument, e.g. `.\install_open62541.ps1 1.4.16`;
   without argument, a default version is used)
2. Build `open62541` as a DLL with security support
   and install it into `devOpcuaSup/open62541/lib-open62541`
   (the module is configured to install a copy of the DLL, see
   [deployment modes](../reference/deployment_modes.md))
3. Create the corresponding `configure/CONFIG_SITE.local` configuration
   (an existing file is saved as `CONFIG_SITE.local.bak`;
   earlier backups are kept)

Options:

* `-Architecture x64|Win32|ARM64` selects the target architecture
  (default `x64`, for `T_A=windows-x64`; use `Win32` for `T_A=win32-x86`).
* `-OpenSSLRoot <path>` points to the OpenSSL installation.
  Without it, the script looks in the usual installation locations
  for the selected architecture.
* `-LibXml2Root <path>` and `-IconvRoot <path>` point to the libxml2 and iconv
  installations. If both are given, support for structures is enabled
  and their paths are added to `CONFIG_SITE.local`;
  otherwise the module is configured without structure support.
  The module links against `libxml2.lib` and `libiconv.lib`.
  vcpkg names the iconv library `iconv.lib`:
  provide a copy named `libiconv.lib` in the same directory.

You may have to allow running local scripts, e.g. by using
`powershell -ExecutionPolicy Bypass -File .\install_open62541.ps1`.

#### Manual Installation with MSVC

* Unpack the open62541 distribution.
  Create a build directory on the top level and `cd` into it.
  We'll go with the usual convention of calling it `build` .

* A reasonable option setting for running `cmake` would look like this:

  ```shell
  cmake .. -DBUILD_SHARED_LIBS=ON \
           -DCMAKE_BUILD_TYPE=RelWithDebInfo \
           -DUA_ENABLE_ENCRYPTION=OPENSSL
  ```

  plus `-DCMAKE_INSTALL_PREFIX=/other/location`
  if you want to select where things are installed.

  The cmake configuration seems to have a bug (seen on 1.3.6)
  that always selects `Release` for the path of the library to install.
  The easiest fix is to replace that string
  with the appropriate path (`Debug`)
  in two places in the block
  between lines 35 and 55 of the file `cmake_install.cmake`.

* Run `cmake --build .` followed by `cmake --install .`
  to build and install the library.

(devsup-conf-open62541)=
## Configure the Device Support Module

Inside the `configure` subdirectory or one level above the TOP location,
create a file `RELEASE.local`
that sets `EPICS_BASE` to the absolute path of your EPICS installation.

Inside the `configure` subdirectory or one level above the TOP location,
create a file `CONFIG_SITE.local`
that sets the absolute path of your Open62541 installation
as well as its build and deploy features if necessary.
You also need to configure the locations
of the other dependencies that you installed.

```makefile
# Path to the Open62541 C++ installation
OPEN62541 = /other/location

# How the Open62541 shared libraries are deployed
# (See the Reference for more details and recommendations)
#   SYSTEM = shared libs are in a system location
#   PROVIDED = shared libs are in $(OPEN62541_SHRLIB_DIR)
#   INSTALL = shared libs are installed (copied) into this module
#   EMBED = link Open62541 code statically into libopcua,
#           the Open62541 libraries are not required on target system
OPEN62541_DEPLOY_MODE = PROVIDED
OPEN62541_LIB_DIR = $(OPEN62541)/lib
OPEN62541_SHRLIB_DIR = $(OPEN62541_LIB_DIR)
# How the Open62541 libraries were built
OPEN62541_USE_CRYPTO = YES
# Use libxml2 to read the server's type dictionaries
# (required for structure and enum support)
OPEN62541_USE_XMLPARSER = YES
```

`OPEN62541_USE_CRYPTO` enables OPC UA security
and requires an open62541 library built with encryption support
(`UA_ENABLE_ENCRYPTION=OPENSSL`, see above).

`OPEN62541_USE_XMLPARSER` enables reading the type dictionaries
from the server using libxml2.
This is needed to use custom (server-defined) structured data types
and enumerations
(e.g. setting the state strings of mbbi/mbbo records from the enum choices),
as well as for the `opcuaShowTypes` iocsh command.
It also requires an open62541 library built with
`UA_ENABLE_TYPEDESCRIPTION=ON` (the default).
Without the XML parser, the libxml2 dependency is not needed,
but server-defined structures and enumerations can not be used.

See [Deployment Modes](deployment-modes) for details and recommendations
on which mode to choose for your platform and situation.

This open62541 related configuration
is only needed in the Device Support module.
During the build,
it creates a `CONFIG_OPCUA` file that is automatically included
by all downstream (IOC-generating) modules and applications.
This ensures that the configuration is always consistent.

### Windows Specifics

All paths in EPICS build configuration files
must use Windows "short names" where needed, e.g.

```makefile
OPEN62541 = C:/PROGRA~2/open62541-1.3.6-MinGW/
```

If you're using MSYS2/MinGW,
you need to set the location of the MSYS2 environment
in a CONFIG_SITE file, e.g.

```makefile
# Location of the MSYS2 environment (UCRT64)
MSYSTEM_PREFIX = C:/msys64/ucrt64
```

(For the older `MINGW64` environment, that would be `C:/msys64/mingw64`.)

When using MSVC,
you need to add the settings for the dependencies
that you installed in non-system locations:

```makefile
# Prerequisites: libxml2 iconv
LIBXML2 = C:/dependency/location/libxml2-2.9.3
ICONV = C:/dependency/location/iconv-1.14
```

As always on Windows,
the build environment as well as the runtime environment (for any IOC)
need to have the locations of all DLLs in the PATH
to be able to run binaries (also applies to the unit tests).
You will need to add the appropriate locations for EPICS Base,
the opcua module, the open62541 library and all other dependencies you installed.
Alternatively,
you can put copies of all needed DLLs into the location of the binaries.
(Remember that `make distclean` will remove those copies.)

:::{caution}
Over time, Windows systems will have a large number
of possibly different DLLs with the same names and/or versions
being used concurrently on the system -
a situation that is hard to maintain
and known as [DLL Hell](https://en.wikipedia.org/wiki/DLL_Hell).

If you want your IOC binaries to be deployable
without depending on specific DLLs being present on the target system,
consider linking your IOCs statically.
(Note that static builds are not available when using the evaluation bundles.)
:::

(known-issues-open62541)=
## Known issues

* **Limits for structured data types.**
  open62541 restricts the size of the type descriptions
  it uses for structured (custom) data types:
  a structure can have at most 255 members per structure level,
  and the in-memory size of a structure
  (as recorded in its type descriptor) is limited to 64 KiB.
  The Device Support ignores structured types
  that exceed these limits.
  It prints an error message when it loads the type dictionary,
  and records that use these types will not work.

* **open62541 v1.3 does not build with OpenSSL 4.**
  Use OpenSSL 3 (or older) when building the v1.3 series
  with encryption support,
  or switch to v1.4 or v1.5.

* **No X.509 user authentication with open62541 v1.3 and older.**
  With open62541 versions up to and including v1.3,
  authentication of the client (user) to the server
  using an X.509 Certificate Identity Token does not work.
  Username/password authentication and the
  communication security (signing/encryption) are not affected.

## Credits

The adaption of the open62541 client library
has been done by Dirk Zimoch (PSI)
with help from Carsten Winkler (HZB/BESSY II).
Additional EPICS build system magic by Ralph Lange (ITER).

<!-- Links -->

[windows-howto]: https://docs.epics-controls.org/en/latest/getting-started/installation-windows.html
[python]: https://www.python.org/downloads/windows/
[libxml2-mhils]: https://github.com/mhils/libxml2-win-binaries/releases
[libxml2-xmlsoft]: http://xmlsoft.org/sources/win32/64bit/
[openssl.slpro]: https://slproweb.com/products/Win32OpenSSL.html
