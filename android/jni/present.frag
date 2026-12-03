#version 450
// The frame (the player's output, stored UNORM as written) sampled linearly into a
// UNORM swapchain image: the stored values, scaled; alpha opaque.
layout(set = 0, binding = 0) uniform sampler2D frame;
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 colour;
void main()
{
    colour = vec4(texture(frame, uv).rgb, 1.0);
}
