#include "Core/Templates/NumericLimits.h"
#include "RendererCore/MaterialSampler.h"

FRHISamplerStateDesc MaterialSampler::GetDesc()
{
    FRHISamplerStateDesc SamplerDesc;
    SamplerDesc.AddressU       = ESamplerMode::Wrap;
    SamplerDesc.AddressV       = ESamplerMode::Wrap;
    SamplerDesc.AddressW       = ESamplerMode::Wrap;
    SamplerDesc.ComparisonFunc = EComparisonFunc::Unknown;
    SamplerDesc.Filter         = ESamplerFilter::Anistrotopic;
    SamplerDesc.MaxAnisotropy  = 16;
    SamplerDesc.MaxLOD         = TNumericLimits<float>::Max();
    SamplerDesc.MinLOD         = 0.0f;
    SamplerDesc.MipLODBias     = 0.0f;
    return SamplerDesc;
}
