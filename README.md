# What is it?
The [EspoTek Labrador](http://espotek.com/labrador) is an open-source board that turns your PC, Raspberry Pi, or Android Smartphone into a full-featured electronics lab bench, complete with oscilloscope, signal generator, and more.

This repo hosts all of the software and hardware that makes Labrador possible.

# Tutorial
If you're new to Labrador or oscilloscopes in general, I strongly recommend checking out the fantastic [tutorial series](https://www.wellys.com/posts/courses_electronics/) produced by Lief Koepsel.  It features well-written, rich articles as well as video content that explains everything more clearly than I ever could!

# Getting Started
The Labrador app runs on Windows, macOS, Linux (including Raspberry Pi) and Android.  Download it from the [latest release](https://github.com/espotek-org/Labrador/releases/latest).

The full user manual, including a beginner tutorial, pinout reference and screenshots, is in [`Documentation/`](Documentation/README.md).  The [wiki](https://github.com/espotek-org/Labrador/wiki) has the original documentation, much of which describes the older Qt app.

## The older Qt app
The Qt app is no longer developed.  Its last build is archived under [continuous-qt-legacy](https://github.com/espotek-org/Labrador/releases/tag/continuous-qt-legacy), and its source, along with the old Android app and the original `librador` library, is in [`.deprecated/`](.deprecated/README.md).

## Building from Source
The app is in `Unified_App/`.  Clone with submodules, then build with CMake:
```
git clone --recurse-submodules https://github.com/espotek-org/Labrador.git
cd Labrador/Unified_App
make linux    # or: macos, pi, windows, android
```
[`Unified_App/README.md`](Unified_App/README.md#building) lists what to install first on each platform.

To build the AVR software, I use Atmel Studio 7.  Just load up the .atsln located in the `/AVR_Code` directory and push F7.  You can alternatively use open-source command-line AVR tools from GNU if you don't want to install a full IDE.  Instructions for doing so are given in the [Building the firmware](https://github.com/espotek-org/Labrador/wiki/Building-from-source#building-the-firmware) section of the wiki.  If you already have the GNU AVR tools installed, you can jump straight to the [firmware Makefile](https://github.com/espotek-org/Labrador/blob/master/AVR_Code/USB_BULK_TEST/Makefile) and start building.  The wiki includes troubleshooting tips in case you run into issues.

The PCB files can be edited in KiCAD 5.0 or later.

## udev rules
The Linux packages install these for you.  If you built from source, add them yourself to access the USB device without root. On NixOS, add to your `configuration.nix`:
```nix
services.udev.extraRules = ''
  ENV{ID_VENDOR_ID}=="03eb", ENV{ID_MODEL_ID}=="ba94", MODE="0666"
  ENV{ID_VENDOR_ID}=="03eb", ENV{ID_MODEL_ID}=="a000", MODE="0666"
  ENV{ID_VENDOR_ID}=="03eb", ENV{ID_MODEL_ID}=="2fe4", MODE="0666"
'';
```
On other distros, copy `Unified_App/packaging/69-labrador.rules` to `/etc/udev/rules.d/` and run `sudo udevadm control --reload-rules`. Unplug and replug the device after applying rules.

# Extras
There are community contributed 3D printable cases available at Thingiverse, courtesy of SpaceBex, Bostwickenator and carterw:
* https://www.thingiverse.com/thing:3188243
* https://www.thingiverse.com/thing:4705392
* https://www.thingiverse.com/thing:7400465


Dave Messink has designed [a case that can be laser cut from 3mm plywood](https://github.com/espotek-org/Labrador/files/13813693/Re__Labrador_Case.1.zip).  The [binding posts](https://www.amazon.com/dp/B07YKYP8MN) and [cables](https://www.amazon.com/dp/B08KZGPTLM) he used are from Amazon.  
![Top view](https://github.com/espotek-org/Labrador/assets/22040436/7245c645-ce89-41ae-a505-a47f29ab8875)
![Bottom view](https://github.com/espotek-org/Labrador/assets/22040436/7ac3882c-1c8f-4fad-9f9a-03112eef8ff8)

# Licence
All Desktop software files are licenced under [GNU GPL v3](https://www.gnu.org/licenses/gpl.html).

All Microcontroller software files, with the exception of those provided by Atmel, are licenced under the [3-Clause BSD License](https://opensource.org/licenses/BSD-3-Clause).

All hardware files (schematics, PCB) are licenced under [Creative Commons 4.0 (CC BY-NC-SA)](https://creativecommons.org/licenses/by-nc-sa/4.0/).

# Collaboration
If you want to submit a Pull Request, bug report, or feature request, please feel free to do so here at GitHub.  
If you just want to say hello and remind me that people are actually using my product (or if you just don't want to make a GitHub account), please email admin@espotek.com

Thanks to all.  
~Chris
