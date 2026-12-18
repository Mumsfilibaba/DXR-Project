#pragma once
#include "RHI/RHISamplerState.h"

struct RENDERERCORE_API MaterialSampler
{
    /** @return Returns the description of the sampler every material samples its textures with */
    NODISCARD static FRHISamplerStateDesc GetDesc();
};
