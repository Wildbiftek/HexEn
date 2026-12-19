// Standalone network research DLL. Do not link into the overlay.
#include <windows.h>
#include <cstdint>
extern "C" int hexen_pointwise_sme(const float*,const float*,float*,size_t,size_t,size_t);
extern "C" __declspec(dllexport) int pointwise(const float* x,const float* kernel,
        float* out,size_t pixels,size_t in,size_t channels) {
    if(!x || !kernel || !out || !in || !pixels || !channels || pixels%16 || channels%16 ||
       !IsProcessorFeaturePresent(PF_ARM_SME_INSTRUCTIONS_AVAILABLE)) return 0;
    return hexen_pointwise_sme(x,kernel,out,pixels,in,channels);
}
