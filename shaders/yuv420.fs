#version 330

in vec2 fragTexCoord;
out vec4 finalColor;

uniform sampler2D texture_y;
uniform sampler2D texture_u;
uniform sampler2D texture_v;
uniform sampler2D texture_a;
uniform int       has_alpha;

void main() {
    float y = texture(texture_y, fragTexCoord).r;
    float u = texture(texture_u, fragTexCoord).r - 0.5;
    float v = texture(texture_v, fragTexCoord).r - 0.5;

    // BT.709 YUV -> RGB
    float r = y + 1.5748 * v;
    float g = y - 0.1873 * u - 0.4681 * v;
    float b = y + 1.8556 * u;

    float a = 1.0;
    if (has_alpha != 0) {
        a = texture(texture_a, fragTexCoord).r;
    }

    finalColor = vec4(clamp(r, 0.0, 1.0),
                      clamp(g, 0.0, 1.0),
                      clamp(b, 0.0, 1.0),
                      a);
}
