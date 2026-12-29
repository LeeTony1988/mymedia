#version 440

layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 fragColor;
layout(binding = 1) uniform sampler2D texColor;

void main()
{
    fragColor = texture(texColor, uv);
}
