#version 450
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require
#extension GL_EXT_shader_atomic_int64 : require
// The same storage descriptor as drTarget. Only the naturally aligned
// winner plane is accessed through this view during rasterization.
//@MAHO_UBO_BLOCK@
