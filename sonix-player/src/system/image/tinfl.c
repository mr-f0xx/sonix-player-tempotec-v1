// miniz's streaming inflate, compiled into this one translation unit.
//
// miniz_export.h stubs MINIZ_EXPORT out to nothing, so every file that
// includes tinfl_impl.inc defines the decompressor itself. png_scaled and the
// other image helpers use the plain declarations in miniz_tinfl.h rather than
// keeping a second copy of the implementation.

#include "miniz/tinfl_impl.inc"
