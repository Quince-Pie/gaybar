// Shared by the panel field builder, software rasterizer and SkSL.
// unit is the device-pixel length of one point. For subpixel hit and
// region tests, zero requests an unquantized geometric distance.
float3 panel_shape(float dx, float dy, float hw, float hh, float r,
                   float circular_x, float circular_y, float oval, float unit) {
    float x = abs(dx) - hw;
    float y = abs(dy) - hh;
    float sx = dx >= 0.0 ? 1.0 : -1.0;
    float sy = dy >= 0.0 ? 1.0 : -1.0;
    float k = r * 1.528665;
    if ((x < -k || y < -k) && oval == 0.0) {
        return x > y ? float3(x, sx, 0.0) : float3(y, 0.0, sy);
    }
    float extent = k + (r-k) * max(circular_x, circular_y);
    float qx = x + extent;
    float qy = y + extent;
    float mx = max(0.0, qx);
    float my = max(0.0, qy);
    float m = sqrt(mx*mx + my*my);
    float gx = (m > 0.0 ? mx/m : (qx > qy ? 1.0 : 0.0)) * sx;
    float gy = (m > 0.0 ? my/m : (qx > qy ? 0.0 : 1.0)) * sy;
    float line = min(0.0, max(qx, qy));
    float dist;
    if (circular_x == 1.0 && circular_y == 1.0) {
        dist = line + m - r;
    } else {
        float a = max(0.0, (x+k)/k);
        float b = max(0.0, (y+k)/k);
        float len = sqrt(a*a + b*b);
        float hi = max(a,b);
        float t = hi > 0.0 ? min(a,b)/hi : 0.0;
        // The GLES host requests precise evaluation where available.
        // Contracting this polynomial can change a half-distance tie.
        /*@precise*/ float poly = (((3.15601 - t*0.926054)*t - 3.64122)*t + 1.26803)*t + 0.268531;
        float curve = (len + 1.0) - 1.0/(1.0 - t*t*min(1.0,len)*poly);
        float ca = max(0.0, a*1.528665 - 0.528665);
        float cb = max(0.0, b*1.528665 - 0.528665);
        float circle = sqrt(ca*ca+cb*cb)*0.65416557 + 0.34583443;
        float u = curve + (circle-curve)*circular_x;
        float v = curve + (circle-curve)*circular_y;
        float sign_axis = b > a ? 1.0 : -1.0;
        float w = sat1((0.5-sign_axis)+sign_axis*t);
        float corner = u + (v-u)*w - 1.0;
        if (unit > 0.0) {
            float arc = near_half(near_half(corner)*(k/unit));
            dist = near_half(near_half(line/unit)+arc)*unit;
            gx = near_half(gx);
            gy = near_half(gy);
        } else {
            dist = line + k*corner;
        }
    }

    if (oval > 0.0 && hh > 0.0) {
        float ey = hw*dy/hh;
        float len = sqrt(dx*dx+ey*ey);
        if (len > 0.0) {
            float ex = dx/len;
            ey /= len;
            if (unit > 0.0) {
                gx = near_half(near_half(gx)+(near_half(ex)-near_half(gx))*oval);
                gy = near_half(near_half(gy)+(near_half(ey)-near_half(gy))*oval);
            } else {
                gx += (ex-gx)*oval;
                gy += (ey-gy)*oval;
            }
        }
    }
    if (unit > 0.0) {
        float sq = near_half(near_half(gx*gx)+gy*gy);
        if (sq > 0.0) {
            float inv = near_half(1.0/sqrt(sq));
            gx = near_half(gx*inv);
            gy = near_half(gy*inv);
        }
    } else if (oval > 0.0) {
        float mlen = sqrt(gx*gx+gy*gy);
        if (mlen > 0.0) {
            gx /= mlen;
            gy /= mlen;
        }
    }
    return float3(dist, gx, gy);
}

float3 panel_union(float3 a, float3 b, float spacing) {
    float facing = a.y*b.y + a.z*b.z;
    float w = sat1(0.5 - 0.5*facing) * max(spacing, 0.0001);
    if (spacing <= 0.0 || w <= 1.e-6) return b.x < a.x ? b : a;
    float h = sat1((a.x-b.x)*0.5/w + 0.5);
    if (h <= 0.0) return a;
    if (h >= 1.0) return b;
    return float3(a.x+(b.x-a.x)*h-w*h*(1.0-h), a.y+(b.y-a.y)*h, a.z+(b.z-a.z)*h);
}
