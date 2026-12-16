FROM ghcr.io/wiiu-env/devkitppc:20260504

COPY --from=ghcr.io/wiiu-env/libmocha:20260331-50fefdf /artifacts $DEVKITPRO

RUN dkp-pacman -Syu --noconfirm --needed wiiu-sdl2 wiiu-sdl2_ttf && dkp-pacman -Scc --noconfirm

WORKDIR /project
