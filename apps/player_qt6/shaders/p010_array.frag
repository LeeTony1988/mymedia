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

layout(binding = 1) uniform sampler2DArray texY;
layout(binding = 2) uniform sampler2DArray texUV;

void main()
{
    vec3 yCoord = vec3(clamp(uv * uvBounds.xy, vec2(0.0), uvBounds.zw), sliceParams.x);
    vec3 uvCoord = vec3(clamp(uv * uvBounds.xy, vec2(0.0), sliceParams.yz), sliceParams.x);
    const float unorm16 = 65535.0;
    const float lowBitScale = 64.0;
    const float fullScale = 1023.0;
    vec3 sampled = vec3(texture(texY, yCoord).r, texture(texUV, uvCoord).rg);
    vec3 code10 = floor(floor(sampled * unorm16 + 0.5) / lowBitScale);
    vec4 yuv = vec4(code10 / fullScale, 1.0);
    vec3 rgb = vec3(dot(colorRow0, yuv), dot(colorRow1, yuv), dot(colorRow2, yuv));
    fragColor = vec4(clamp(rgb, 0.0, 1.0), 1.0);
}
