# snx-play: the box where the mini-server builds and runs ScarletNX (mini-pr.sh). Arch, with the packages of the
# Linux job of .github/workflows/build.yml, and vulkan-intel for the HD 520 (Fernando, 2026-12-17)
FROM archlinux:latest
RUN pacman -Syu --noconfirm --needed cmake ninja meson make patch nasm perl python git clang lld llvm qemu-user pkgconf \
        sdl3 libx11 libxtst libxrandr libxss mesa vulkan-icd-loader vulkan-intel vulkan-swrast glslang jq gdb && \
    pacman -Scc --noconfirm
