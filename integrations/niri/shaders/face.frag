uniform sampler2D pyramid;
uniform sampler2D field_tex;
uniform ivec2 popup;
uniform ivec2 offset;
uniform vec4 u_opt[14], u_p[14], u_elem_box[8], u_elem_shape[8], u_mip_rects[16];

vec4 sample_original(vec2 p) {
    return texelFetch(source, scene(popup + ivec2(floor(p))), 0);
}
vec4 sample_field(vec2 p) {
    return texture(field_tex, p / vec2(textureSize(field_tex, 0)));
}

vec4 sample_pyramid(vec2 uv, float lod);
vec4 sample_mip_level(vec2 uv, int level) {
    vec4 r = u_mip_rects[level];
    vec2 p = clamp(uv * r.xy - 0.5, vec2(0.), r.xy - 1.);
    ivec2 a = ivec2(p) + ivec2(r.wz);
    ivec2 b = min(a + 1, ivec2(r.wz + r.xy) - 1);
    vec2 t = fract(p);
    vec4 top = mix(texelFetch(pyramid, a, 0), texelFetch(pyramid, ivec2(b.x,a.y), 0), t.x);
    vec4 bottom = mix(texelFetch(pyramid, ivec2(a.x,b.y), 0), texelFetch(pyramid, b, 0), t.x);
    return mix(top, bottom, t.y);
}

vec4 glass_face(vec2 coord);
void main() {
    color = glass_face(gl_FragCoord.xy + vec2(offset));
}

// Use exactly the shape, ray, tone, highlight and interaction functions
// compiled for the Gaybar raster and Graphite renderers.
#define float2 vec2
#define float3 vec3
#define float4 vec4
#define half4 vec4
#define main glass_face
