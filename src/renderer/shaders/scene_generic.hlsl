// The forward shaders without the shader programs: every draw but a program's, and a program's own
// stand-in while the driver compiles its chunk (preview_d3d12.cpp ForwardPso).
#define ECHO_NO_PROGRAMS 1
#include "scene.hlsl"
