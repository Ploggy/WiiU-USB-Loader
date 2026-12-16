FROM ghcr.io/wiiu-env/devkitppc:20260504

# The image already includes wiiu-sdl2 and wiiu-sdl2_ttf.
COPY --from=ghcr.io/wiiu-env/libmocha:20260331-50fefdf /artifacts $DEVKITPRO

WORKDIR /project
