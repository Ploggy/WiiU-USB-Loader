// Cover carousel: downloads GameTDB full covers and draws them as 3D cases.
#pragma once
#include <SDL2/SDL.h>
void carouselInit(int count);
void carouselSetGame(int i, const char *id6, SDL_Texture *icon);
void carouselDraw(SDL_Renderer *ren, int sel);
void carouselStop(void); // stops downloading; drawing again restarts it
