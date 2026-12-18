// The miniaudio implementation (and Ogg Vorbis decoding through stb_vorbis), compiled once. Only engine/audio uses
// miniaudio. Built without warnings (third-party code).
#define STB_VORBIS_HEADER_ONLY
#include "extras/stb_vorbis.c"

#define MINIAUDIO_IMPLEMENTATION
#define MA_NO_ENCODING
#define MA_NO_GENERATION
#include "miniaudio.h"

#undef STB_VORBIS_HEADER_ONLY
#include "extras/stb_vorbis.c"
