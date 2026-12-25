# Deprecated

What the [Unified App](../Unified_App/README.md) replaced. It is kept so that
the old apps can still be read and built, and is no longer developed: please
don't open pull requests against it.

| Here | What it was |
|---|---|
| `Desktop_Interface/` | The Qt app for Windows, macOS and Linux |
| `Android_App/` | The old Android app |
| `Librador_API/` | The original `librador` library, its demos and MATLAB/Octave bindings. The maintained copy is `Unified_App/librador/` |
| `labrador_bootstrap_pi` | Script that built and installed the Qt app on a Raspberry Pi |
| `flake.nix`, `flake.lock` | Nix package of the Qt app |

The Qt app's last build is archived as
[continuous-qt-legacy](https://github.com/espotek-org/Labrador/releases/tag/continuous-qt-legacy).

## Building the Qt app

It still needs `libdfuprog/` from the top of the repository, so clone the whole
thing with submodules. With Qt 5.15, libusb 1.0, FFTW 3 and Eigen 3 installed:

```
git clone --recurse-submodules https://github.com/espotek-org/Labrador.git
cd Labrador/.deprecated/Desktop_Interface
QT_SELECT=qt5 qmake
make
sudo make install
```

The GitHub workflows that packaged it are in the history, at the commit it was
last released from:
[`ca19d214`](https://github.com/espotek-org/Labrador/tree/ca19d214f9ae46b717da435d090facefec1022cb/.github/workflows).

With Nix, from the top of the repository:
`nix build './.deprecated?submodules=1'`.
