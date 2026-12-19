// Webcam overlay, drawn straight into the encoder's NV12 frame (no extra copies, no CPU work).
// Two tiny draws per frame: plane 0 (Y, full res, R8 RTV) and plane 1 (UV, half res, R8G8 RTV).
// Rounded-rect signed distance field gives the anti-aliased mask, the corner radius and the border.

cbuffer Params : register(b0) {
    float4 camRect;   // x, y, w, h of the camera image in luma pixels
    float4 prm;       // x radius, y border width, z source format (0 NV12, 1 YUY2, 2 BGRA), w plane (0 Y, 1 UV)
    float4 border;    // border colour as BT.709 limited-range Y, Cb, Cr
    float4 camSize;   // source texture width, height
};
Texture2D<float4> t0 : register(t0);   // NV12: Y plane (R8) | YUY2: packed (RGBA = Y0 U Y1 V) | BGRA
Texture2D<float4> t1 : register(t1);   // NV12: UV plane (R8G8)
SamplerState smp : register(s0);

float4 vsmain(uint id : SV_VertexID) : SV_Position {
    float2 p = float2((id << 1) & 2, id & 2);          // fullscreen triangle over the viewport
    return float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
}

float3 Yuv601ToRgb(float3 c) {                          // webcams: BT.601 limited range
    float y = (c.x - 16.0 / 255.0) * 1.164383;
    float u = c.y - 0.5, v = c.z - 0.5;
    return float3(y + 1.596027 * v, y - 0.391762 * u - 0.812968 * v, y + 2.017232 * u);
}
float3 RgbTo709(float3 c) {                             // encoder input: BT.709 limited range
    float y = dot(c, float3(0.2126, 0.7152, 0.0722));
    return float3(16.0 / 255.0 + y * (219.0 / 255.0),
                  0.5 + (c.b - y) / 1.8556 * (224.0 / 255.0),
                  0.5 + (c.r - y) / 1.5748 * (224.0 / 255.0));
}
float3 Camera(float2 tc) {
    float3 rgb;
    if (prm.z < 0.5) {
        rgb = Yuv601ToRgb(float3(t0.SampleLevel(smp, tc, 0).r, t1.SampleLevel(smp, tc, 0).rg));
    } else if (prm.z < 1.5) {
        int2 p = clamp(int2(tc * camSize.xy), int2(0, 0), int2(camSize.xy) - 1);
        float4 t = t0.Load(int3(p.x >> 1, p.y, 0));
        rgb = Yuv601ToRgb(float3((p.x & 1) ? t.b : t.r, t.g, t.a));
    } else {
        rgb = t0.SampleLevel(smp, tc, 0).rgb;
    }
    return RgbTo709(saturate(rgb));
}
float RoundRect(float2 p, float2 halfSize, float r) {
    float2 q = abs(p) - halfSize + r;
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;
}

float4 psmain(float4 pos : SV_Position) : SV_Target {
    const bool uvPlane = prm.w > 0.5;
    float2 luma = uvPlane ? pos.xy * 2.0 : pos.xy;      // UV texel i covers luma 2i..2i+2 (centre 2i+1)
    float2 halfSize = camRect.zw * 0.5;
    float2 p = luma - (camRect.xy + halfSize);
    float r = prm.x, bw = prm.y;
    float px = uvPlane ? 2.0 : 1.0;                       // anti-alias over one output pixel
    float dOuter = RoundRect(p, halfSize + bw, r > 0.0 ? r + bw : 0.0);
    float dInner = RoundRect(p, halfSize, r);
    float alpha = saturate(0.5 - dOuter / px);
    float camMix = bw > 0.0 ? saturate(0.5 - dInner / px) : 1.0;
    float3 yuv = lerp(border.xyz, Camera(saturate((luma - camRect.xy) / camRect.zw)), camMix);
    return uvPlane ? float4(yuv.y, yuv.z, 0, alpha) : float4(yuv.x, 0, 0, alpha);
}
