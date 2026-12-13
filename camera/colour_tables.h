// Generated from the Windows driver's Intel AIQ tuning (windrv/cpf/*.json, cmc color_matrices).
// Per light source, warmest last: ISP white balance gains (Bayer R, B; G = 1) and the ISP's
// YCgCo->RGB matrix = CCM (camera RGB -> linear sRGB) x ISP default YCgCo->RGB.
struct colour_point { const char *light; int cct; float wb_r, wb_b; float y2r[9]; };
static const struct colour_point colour_rear[4] = {  // OV8865
    {"D65", 6990, 2.2655f, 1.3838f, {1.0000f, -2.0201f, 2.0615f, 1.0000f, 2.8414f, 0.3155f, 1.0000f, -2.0975f, -1.7431f}},
    {"D50", 5014, 1.9394f, 1.6842f, {1.0000f, -2.0429f, 1.8568f, 1.0000f, 2.6343f, 0.2028f, 1.0000f, -2.4326f, -1.8602f}},
    {"F11(TL84)", 3833, 1.8286f, 2.3063f, {1.0000f, -1.6444f, 1.9195f, 1.0000f, 2.8803f, 0.0730f, 1.0000f, -2.4583f, -2.0613f}},
    {"A", 2919, 1.2995f, 2.6122f, {1.0000f, 0.0606f, 1.9184f, 1.0000f, 3.5457f, 0.1681f, 1.0000f, -2.4304f, -2.5368f}},
};
static const struct colour_point colour_front[4] = {  // OV2740
    {"D65", 6990, 2.0984f, 1.2736f, {1.0000f, -2.0203f, 1.7559f, 1.0000f, 2.4808f, 0.2378f, 1.0000f, -1.9834f, -1.5759f}},
    {"D50", 5014, 1.8156f, 1.5610f, {1.0000f, -2.0394f, 1.6410f, 1.0000f, 2.1907f, 0.1077f, 1.0000f, -2.2852f, -1.6651f}},
    {"F11(TL84)", 3833, 1.5422f, 2.0645f, {1.0000f, -1.5345f, 1.6583f, 1.0000f, 2.6697f, -0.0620f, 1.0000f, -2.2812f, -1.8169f}},
    {"A", 2919, 1.1532f, 2.5098f, {1.0000f, -0.6220f, 1.8466f, 1.0000f, 3.1349f, 0.0474f, 1.0000f, -2.6534f, -2.2328f}},
};
