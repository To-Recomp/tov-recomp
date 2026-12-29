// x360-jp: load address and code range of the image, as XenonRecomp writes them. The prebuilt host (TOV_HOST_ONLY) is compiled
// against these; tools/prepare.py refuses a player's build whose generated ppc_config.h differs.
#pragma once
#ifndef PPC_CONFIG_H_INCLUDED
#define PPC_CONFIG_H_INCLUDED


#define PPC_IMAGE_BASE 0x82000000ull
#define PPC_IMAGE_SIZE 0xF40000ull
#define PPC_CODE_BASE 0x820B0000ull
#define PPC_CODE_SIZE 0x4790C4ull

#ifdef PPC_INCLUDE_DETAIL
#include "ppc_detail.h"
#endif

#endif
