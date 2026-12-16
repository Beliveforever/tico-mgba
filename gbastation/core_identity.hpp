#pragma once

#if defined(WOPLAY_PSP)
#define WOPLAY_CORE_ID "ppsspp"
#define WOPLAY_CORE_NAME "PPSSPP"
#define WOPLAY_DISC_CORE
#elif defined(WOPLAY_SATURN)
#define WOPLAY_CORE_ID "yabasanshiro"
#define WOPLAY_CORE_NAME "YabaSanshiro"
#define WOPLAY_DISC_CORE
#elif defined(WOPLAY_SNES9X)
#define WOPLAY_CORE_ID WOPLAY_SNES_ID
#define WOPLAY_CORE_NAME WOPLAY_SNES_NAME
#elif defined(WOPLAY_FCEUMM)
#define WOPLAY_CORE_ID "fceumm"
#define WOPLAY_CORE_NAME "FCEUmm"
#elif defined(WOPLAY_GENESIS)
#define WOPLAY_CORE_ID "genesis_plus_gx"
#define WOPLAY_CORE_NAME "Genesis Plus GX"
#else
#define WOPLAY_GBA_LINK
#define WOPLAY_CORE_ID "mgba"
#define WOPLAY_CORE_NAME "mGBA"
#endif

#ifndef WOPLAY_OPTION_PREFIX
#define WOPLAY_OPTION_PREFIX WOPLAY_CORE_ID "_"
#endif

#if defined(WOPLAY_GBA_LINK) || defined(WOPLAY_GENESIS) || defined(WOPLAY_FCEUMM) || defined(WOPLAY_SNES9X) || defined(WOPLAY_PSP)
#define WOPLAY_SHADER_WORKSPACE
#endif

#if defined(WOPLAY_HOST) && (defined(WOPLAY_FCEUMM) || defined(WOPLAY_SNES9X) || defined(WOPLAY_GENESIS))
#define WOPLAY_SHARED_NETPLAY
#endif
