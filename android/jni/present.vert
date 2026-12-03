#version 450
// The present pass: one triangle over the swapchain image; uv, the frame's
// coordinate at each corner, from an affine map of the image's NDC (the push
// constants: uv = a.xy * x + a.zw * y + b.xy), which holds the cover crop and the
// pre-rotation (furia_lwp.cpp present_map).
layout(push_constant) uniform Map { vec4 a; vec4 b; } pc;
layout(location = 0) out vec2 uv;
void main()
{
    vec2 p = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2)) * 2.0 - 1.0;
    gl_Position = vec4(p, 0.0, 1.0);
    uv = pc.a.xy * p.x + pc.a.zw * p.y + pc.b.xy;
}
