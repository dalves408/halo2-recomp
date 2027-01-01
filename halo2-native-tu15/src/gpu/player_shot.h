/* player_shot.h - F12 saves the picture on the screen (player_shot.c). */
#ifndef HALO2_PLAYER_SHOT_H
#define HALO2_PLAYER_SHOT_H
#include <d3d11.h>
#include <stdint.h>
/* once per shown frame, on the render thread, with the finished picture (B8G8R8A8) */
void halo2_player_shot_frame(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *src, uint32_t w, uint32_t h);
#endif
