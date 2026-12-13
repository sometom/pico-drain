# Compiling on Alpine Linux

These instructions cover building both the host verification tests (`make test`) and the Raspberry Pi Pico 2 W `.uf2` firmware (`make`) on Alpine Linux (`musl` libc).

> **CI Coupling**: `.github/workflows/release.yml` directly extracts and executes the build block below inside `alpine:3.21`, so this guide and the CI pipeline share a single source of truth.

---

## 1. Enable the `community` Repository
Ensure the `community` repository is uncommented in `/etc/apk/repositories` (the ARM bare-metal toolchain packages live there):

```sh
cat /etc/apk/repositories
apk update
```

---

## 2. Automated Setup & Build Script (Executed by GitHub Actions)

Run the following steps inside Alpine Linux 3.21 (edit `include/api.h` first if building with your own Wi-Fi/API credentials):

<!-- ALPINE_CI_BUILD_START -->
```sh
apk add --no-cache \
    build-base \
    cmake \
    ninja \
    git \
    python3 \
    libusb-dev \
    linux-headers \
    pkgconf \
    gcc-arm-none-eabi \
    g++-arm-none-eabi \
    binutils-arm-none-eabi \
    newlib-arm-none-eabi

git clone --depth 1 --branch 2.1.1 https://github.com/raspberrypi/pico-sdk.git /opt/pico-sdk
git -C /opt/pico-sdk submodule update --init --depth 1 \
    lib/cyw43-driver lib/lwip lib/tinyusb lib/mbedtls
export PICO_SDK_PATH=/opt/pico-sdk

git clone --depth 1 --branch 2.1.1 https://github.com/raspberrypi/picotool.git /tmp/picotool
cmake -S /tmp/picotool -B /tmp/picotool/build -DPICO_SDK_PATH="$PICO_SDK_PATH"
cmake --build /tmp/picotool/build -j"$(nproc)"
cmake --install /tmp/picotool/build
rm -rf /tmp/picotool

make test
make PICO_BOARD=pico2_w
```
<!-- ALPINE_CI_BUILD_END -->

Output UF2 firmware: `build/drainage_logger.uf2`, `build/rtc_pin_finder.uf2`, and `build/lysimeter_signal_analyzer.uf2`.

*(If `ninja` is unavailable on a custom Alpine mirror, install `samurai` or pass `-G "Unix Makefiles"` to CMake.)*

---

## 3. Optional Alpine `Dockerfile`

```dockerfile
FROM alpine:3.21

RUN apk add --no-cache \
    build-base cmake ninja git python3 libusb-dev linux-headers pkgconf \
    gcc-arm-none-eabi g++-arm-none-eabi binutils-arm-none-eabi newlib-arm-none-eabi

ENV PICO_SDK_PATH=/opt/pico-sdk
RUN git clone --depth 1 --branch 2.1.1 https://github.com/raspberrypi/pico-sdk.git ${PICO_SDK_PATH} \
 && git -C ${PICO_SDK_PATH} submodule update --init --depth 1 lib/cyw43-driver lib/lwip lib/tinyusb lib/mbedtls \
 && git clone --depth 1 --branch 2.1.1 https://github.com/raspberrypi/picotool.git /tmp/picotool \
 && cmake -S /tmp/picotool -B /tmp/picotool/build -DPICO_SDK_PATH=${PICO_SDK_PATH} \
 && cmake --build /tmp/picotool/build -j"$(nproc)" \
 && cmake --install /tmp/picotool/build \
 && rm -rf /tmp/picotool

WORKDIR /workspace
CMD ["sh", "-c", "make test && make PICO_BOARD=pico2_w"]
```
