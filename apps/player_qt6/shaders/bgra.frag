#version 440

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 fragColor;

layout(std140, binding = 0) uniform VideoUniforms
{
    vec4 colorRow0;
    vec4 colorRow1;
    vec4 colorRow2;
    vec4 rect;
    vec4 uvBounds;
    vec4 sliceParams;
};

layout(binding = 1) uniform sampler2D texColor;
void main()
{
    vec2 coord = clamp(uv * uvBounds.xy, vec2(0.0), uvBounds.zw);
    fragColor = texture(texColor, coord);
}
