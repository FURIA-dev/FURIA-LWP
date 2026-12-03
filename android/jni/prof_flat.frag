#version 450
// The profiler's p_flatfs experiment (furia_prof.h): draw 1's fragment program
// replaced by a constant output, no texture, no discard; its blend kept.
layout(location = 0) out vec4 colour;
void main()
{
    colour = vec4(0.05, 0.03, 0.0, 0.6);
}
