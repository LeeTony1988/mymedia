#version 440

layout(location = 0) in vec2 position;
layout(location = 0) out vec2 uv;

layout(std140, binding = 0) uniform VideoUniforms
{
    vec4 colorRow0;
    vec4 colorRow1;
    vec4 colorRow2;
    vec4 rect;
    vec4 uvBounds;
    vec4 sliceParams;
};

void main()
{
    uv = position;
    vec2 ndc = position * vec2(2.0, -2.0) + vec2(-1.0, 1.0);
    gl_Position = vec4(ndc * rect.xy + rect.zw, 0.0, 1.0);
}
