#if !defined(__wasi__)
#include "aot_graphics_access.hh"
#include "../runtime/software_graphics.hh"

extern "C" GraphicsBase* aot_gfx_create() {
    return new LM::Runtime::SoftwareGraphicsResource<NativeGraphicsAccess>();
}
#endif
