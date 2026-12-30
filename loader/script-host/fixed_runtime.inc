// The helper functions of every generated script, word for word as src/scripting writes them (tests/script_host_main.cpp
// compares). Change them there and here together.
static const unsigned xf_sin_table[200] = {
    0x00000000u, 0x3c8151a4u, 0x3d014e7fu, 0x3d41eabcu, 0x3d813db8u, 0x3da17dafu, 0x3dc1b329u, 0x3de1dc0eu, 0x3e00fba9u, 0x3e1100e7u,
    0x3e20fcb5u, 0x3e30ee4au, 0x3e40d4dcu, 0x3e50aedau, 0x3e607bbbu, 0x3e703a32u, 0x3e7fe932u, 0x3e87c3f8u, 0x3e8f8ab1u, 0x3e97483du,
    0x3e9efc37u, 0x3ea6a5f8u, 0x3eae451cu, 0x3eb5d93cu, 0x3ebd6191u, 0x3ec4ddf8u, 0x3ecc4dcbu, 0x3ed3b081u, 0x3edb05b8u, 0x3ee24d0au,
    0x3ee985cfu, 0x3ef0afc4u, 0x3ef7ca64u, 0x3efed528u, 0x3f02e7d5u, 0x3f065cb3u, 0x3f09c90cu, 0x3f0d2c9du, 0x3f108723u, 0x3f13d86bu,
    0x3f172053u, 0x3f1a5e89u, 0x3f1d92eau, 0x3f20bd45u, 0x3f23dd55u, 0x3f26f2fau, 0x3f29fdf0u, 0x3f2cfe15u, 0x3f2ff328u, 0x3f32dd05u,
    0x3f35bb7bu, 0x3f388e58u, 0x3f3b5569u, 0x3f3e108cu, 0x3f40bf90u, 0x3f436241u, 0x3f45f87fu, 0x3f488228u, 0x3f4afef8u, 0x3f4d6eceu,
    0x3f4fd19au, 0x3f522718u, 0x3f546f26u, 0x3f56a9b5u, 0x3f58d691u, 0x3f5af599u, 0x3f5d069au, 0x3f5f0996u, 0x3f60fe48u, 0x3f62e49fu,
    0x3f64bc7bu, 0x3f6685cbu, 0x3f68405bu, 0x3f69ec1cu, 0x3f6b88fdu, 0x3f6d16cau, 0x3f6e9574u, 0x3f7004eau, 0x3f71650au, 0x3f72b5d4u,
    0x3f73f716u, 0x3f7528bfu, 0x3f764acfu, 0x3f775d25u, 0x3f785fc0u, 0x3f79526eu, 0x3f7a353fu, 0x3f7b0814u, 0x3f7bcaeau, 0x3f7c7db3u,
    0x3f7d205cu, 0x3f7db2d5u, 0x3f7e352fu, 0x3f7ea748u, 0x3f7f0920u, 0x3f7f5ab8u, 0x3f7f9bfeu, 0x3f7fccf3u, 0x3f7feda6u, 0x3f7ffdf8u,
    0x3f7ffdf8u, 0x3f7feda6u, 0x3f7fccf3u, 0x3f7f9bfeu, 0x3f7f5ab8u, 0x3f7f0920u, 0x3f7ea748u, 0x3f7e352fu, 0x3f7db2d5u, 0x3f7d205cu,
    0x3f7c7db3u, 0x3f7bcaeau, 0x3f7b0814u, 0x3f7a353fu, 0x3f79526eu, 0x3f785fc0u, 0x3f775d25u, 0x3f764acfu, 0x3f7528bfu, 0x3f73f716u,
    0x3f72b5d4u, 0x3f71650au, 0x3f7004eau, 0x3f6e9574u, 0x3f6d16cau, 0x3f6b88fdu, 0x3f69ec1cu, 0x3f68405bu, 0x3f6685cbu, 0x3f64bc7bu,
    0x3f62e49fu, 0x3f60fe48u, 0x3f5f0996u, 0x3f5d069au, 0x3f5af599u, 0x3f58d691u, 0x3f56a9b5u, 0x3f546f26u, 0x3f522718u, 0x3f4fd19au,
    0x3f4d6eceu, 0x3f4afef8u, 0x3f488228u, 0x3f45f87fu, 0x3f436241u, 0x3f40bf90u, 0x3f3e108cu, 0x3f3b5569u, 0x3f388e58u, 0x3f35bb7bu,
    0x3f32dd05u, 0x3f2ff328u, 0x3f2cfe15u, 0x3f29fdf0u, 0x3f26f2fau, 0x3f23dd55u, 0x3f20bd45u, 0x3f1d92eau, 0x3f1a5e89u, 0x3f172053u,
    0x3f13d86bu, 0x3f108723u, 0x3f0d2c9du, 0x3f09c90cu, 0x3f065cb3u, 0x3f02e7d5u, 0x3efed528u, 0x3ef7ca64u, 0x3ef0afc4u, 0x3ee985cfu,
    0x3ee24d0au, 0x3edb05b8u, 0x3ed3b081u, 0x3ecc4dcbu, 0x3ec4ddf8u, 0x3ebd6191u, 0x3eb5d93cu, 0x3eae451cu, 0x3ea6a5f8u, 0x3e9efc37u,
    0x3e97483du, 0x3e8f8ab1u, 0x3e87c3f8u, 0x3e7fe932u, 0x3e703a32u, 0x3e607bbbu, 0x3e50aedau, 0x3e40d4dcu, 0x3e30ee4au, 0x3e20fcb5u,
    0x3e1100e7u, 0x3e00fba9u, 0x3de1dc0eu, 0x3dc1b329u, 0x3da17dafu, 0x3d813db8u, 0x3d41eabcu, 0x3d014e7fu, 0x3c8151a4u, 0x00000000u,
};
static const unsigned xf_invtan_table[200] = {
    0x00000000u, 0x3a6e49f5u, 0x3b6e49f5u, 0x3c06099au, 0x3c6e49f5u, 0x3cba2596u, 0x3d06002au, 0x3d36555cu, 0x3d6e09ffu, 0x3d968837u,
    0x3db9aae7u, 0x3de05f6cu, 0x3e054a3cu, 0x3e1c197eu, 0x3e348f11u, 0x3e4e9963u, 0x3e6a23c0u, 0x3e838a5du, 0x3e92a800u, 0x3ea25aeeu,
    0x3eb29110u, 0x3ec33743u, 0x3ed43915u, 0x3ee580e5u, 0x3ef6f8cfu, 0x3f044567u, 0x3f0d10a1u, 0x3f15d389u, 0x3f1e8438u, 0x3f271983u,
    0x3f2f8b26u, 0x3f37d1ccu, 0x3f3fe708u, 0x3f47c5acu, 0x3f4f6977u, 0x3f56cf10u, 0x3f5df42cu, 0x3f64d738u, 0x3f6b776cu, 0x3f71d4a6u,
    0x3f77ef6bu, 0x3f7dc897u, 0x3f81b0b4u, 0x3f845dc8u, 0x3f86ec6cu, 0x3f895dabu, 0x3f8bb289u, 0x3f8dec2du, 0x3f900bb3u, 0x3f921240u,
    0x3f9400fcu, 0x3f95d902u, 0x3f979b5fu, 0x3f994928u, 0x3f9ae361u, 0x3f9c6b0eu, 0x3f9de11au, 0x3f9f4667u, 0x3fa09be1u, 0x3fa1e248u,
    0x3fa31a65u, 0x3fa44502u, 0x3fa562d0u, 0x3fa6746du, 0x3fa77a81u, 0x3fa875a3u, 0x3fa9665au, 0x3faa4d3cu, 0x3fab2abfu, 0x3fabff61u,
    0x3faccb8eu, 0x3fad8fb4u, 0x3fae4c38u, 0x3faf017eu, 0x3fafafd1u, 0x3fb05797u, 0x3fb0f91au, 0x3fb194a7u, 0x3fb22a80u, 0x3fb2baf1u,
    0x3fb34635u, 0x3fb3cc8eu, 0x3fb44e2fu, 0x3fb4cb4bu, 0x3fb54424u, 0x3fb5b8dcu, 0x3fb629a6u, 0x3fb696abu, 0x3fb7001du, 0x3fb7661fu,
    0x3fb7c8d2u, 0x3fb8285fu, 0x3fb884e0u, 0x3fb8de7fu, 0x3fb93554u, 0x3fb9897au, 0x3fb9db12u, 0x3fba2a2cu, 0x3fba76f3u, 0x3fbac16eu,
    0x3fbb09b7u, 0x3fbb4fe8u, 0x3fbb9410u, 0x3fbbd649u, 0x3fbc16a5u, 0x3fbc5532u, 0x3fbc91fbu, 0x3fbccd21u, 0x3fbd06a3u, 0x3fbd3e92u,
    0x3fbd7508u, 0x3fbdaa0du, 0x3fbddda9u, 0x3fbe0fe4u, 0x3fbe40d9u, 0x3fbe7086u, 0x3fbe9f06u, 0x3fbecc4fu, 0x3fbef87bu, 0x3fbf2389u,
    0x3fbf4d8cu, 0x3fbf7681u, 0x3fbf9e7cu, 0x3fbfc57au, 0x3fbfeb8eu, 0x3fc010bfu, 0x3fc03505u, 0x3fc05879u, 0x3fc07b1cu, 0x3fc09cedu,
    0x3fc0bdfdu, 0x3fc0de44u, 0x3fc0fddbu, 0x3fc11cb9u, 0x3fc13ae7u, 0x3fc1586du, 0x3fc1754bu, 0x3fc19192u, 0x3fc1ad32u, 0x3fc1c83bu,
    0x3fc1e2b5u, 0x3fc1fca0u, 0x3fc215fdu, 0x3fc22ed3u, 0x3fc2472cu, 0x3fc25effu, 0x3fc27653u, 0x3fc28d33u, 0x3fc2a39cu, 0x3fc2b991u,
    0x3fc2cf18u, 0x3fc2e432u, 0x3fc2f8dfu, 0x3fc30d28u, 0x3fc3210cu, 0x3fc3348bu, 0x3fc347aeu, 0x3fc35a75u, 0x3fc36cdfu, 0x3fc37ef6u,
    0x3fc390b0u, 0x3fc3a216u, 0x3fc3b329u, 0x3fc3c3f0u, 0x3fc3d46bu, 0x3fc3e493u, 0x3fc3f477u, 0x3fc40410u, 0x3fc4135eu, 0x3fc42268u,
    0x3fc4312fu, 0x3fc43fbcu, 0x3fc44dfdu, 0x3fc45c03u, 0x3fc469cfu, 0x3fc47757u, 0x3fc484adu, 0x3fc491c9u, 0x3fc49eaau, 0x3fc4ab50u,
    0x3fc4b7c3u, 0x3fc4c405u, 0x3fc4d00bu, 0x3fc4dbe8u, 0x3fc4e78au, 0x3fc4f302u, 0x3fc4fe50u, 0x3fc50963u, 0x3fc51455u, 0x3fc51f15u,
    0x3fc529aau, 0x3fc53416u, 0x3fc53e57u, 0x3fc5486fu, 0x3fc55265u, 0x3fc55c29u, 0x3fc565d4u, 0x3fc56f4cu, 0x3fc578abu, 0x3fc581e0u,
};

static void copy_bytes(void* dst, const void* src, int n) {
    for (int i = 0; i < n; ++i)
        static_cast<unsigned char*>(dst)[i] = static_cast<const unsigned char*>(src)[i];
}

static void release_sentinel(int*& s) { if (s) { --*s; s = nullptr; } }

static void free_thread(EXECUTION_THREAD& t) {
    t.currentnode = -1;
    if (t.data) { --t.data->refcount__; t.data = nullptr; }
    release_sentinel(t.event_sentinel);
    release_sentinel(t.function_complete_sentinel);
    release_sentinel(t.function_semaphor_sentinel);
    release_sentinel(t.timeline_sentinel);
    release_sentinel(t.while_sentinel);
    release_sentinel(t.forloop_sentinel);
    release_sentinel(t.repeat_sentinel);
    release_sentinel(t.r15playcinobjective_sentinel);
    t.externalfunctioncallmemslot = -1;
    t.rootexternalfunctioncallmemslot = -1;
}

static float xf_bits(unsigned b) { float f; copy_bytes(&f, &b, 4); return f; }

static unsigned xf_raw(float f) { unsigned b; copy_bytes(&b, &f, 4); return b; }

static float xf_realdiv(EXECUTION_THREAD& t, float a, float b) {
    if (b == 0.0f) {
        reinterpret_cast<void (*)(const char*, int, const char*, ...)>(write_log)(t.graph->name, 8, "realdiv(%x) divide by zero", static_cast<int>(t.currentnode));
        return a;
    }
    return a / b;
}

#ifdef __aarch64__
static float xf_floor(float v) { return quest_numbers::floor(v); }
static unsigned xf_place(float v) { return quest_numbers::to_u32(v); }
#else
static float xf_floor(float v) {
    unsigned i = static_cast<unsigned>(static_cast<int>(v));
    if (static_cast<float>(static_cast<int>(i)) > v) --i;
    return static_cast<float>(static_cast<int>(i));
}
static unsigned xf_place(float v) {
    return v >= -9223372036854775808.0f && v < 9223372036854775808.0f ? static_cast<unsigned>(static_cast<long long>(v)) : 0u;
}
#endif

static float xf_round(float v, unsigned digits) {
    const int d = static_cast<int>(digits);
    float scale = 1.0f;
    if (d != 0) {
        float b = d < 0 ? xf_bits(0x3dcccccdu) : 10.0f;
        int e = d < 0 ? static_cast<int>(0u - digits) : d;
        while (e > 1) {
            if (e & 1) {
                scale *= b;
                --e;
            }
            e >>= 1;
            b *= b;
        }
        scale *= b;
    }
    return xf_floor(scale * v + 0.5f) / scale;
}

static float xf_powi(float v, unsigned power) {
    int e = static_cast<int>(power);
    float r = 1.0f;
    if (e == 0) return r;
    if (e < 0) {
        e = static_cast<int>(0u - power);
        v = 1.0f / v;
    }
    while (e > 1) {
        if (e & 1) {
            r *= v;
            --e;
        }
        e >>= 1;
        v *= v;
    }
    return r * v;
}

static float xf_sin(float x) {
    if (x != x) return 0.0f;
    const float pi = xf_bits(0x40490fdbu), two_pi = xf_bits(0x40c90fdbu), step = xf_bits(0x3c815386u);
    const float sign = x > 0.0f ? 1.0f : -1.0f;
    float a = xf_bits(xf_raw(x) & 0x7fffffffu) / two_pi;
    a = (a - xf_floor(a)) * two_pi;
    const float half = a > pi ? -1.0f : 1.0f;
    a = a / pi;
    a = (a - xf_floor(a)) * pi;
    unsigned i = xf_place(a * 200.0f / pi);
    if (i > 199u) i = 199u;
    const unsigned j = i + 1u > 199u ? 199u : i + 1u;
    const float f = (a - static_cast<float>(static_cast<long long>(i)) * step) / step;
    return (f * xf_bits(xf_sin_table[j]) + (1.0f - f) * xf_bits(xf_sin_table[i])) * (half * sign);
}

static float xf_invsqrt(float x) {
    if (!(xf_bits(0x34000000u) < xf_bits(xf_raw(x) & 0x7fffffffu)) && x == x) return xf_bits(0x7f7fffffu);
    const float half = x * 0.5f;
    float y = xf_bits(0x5f3759dfu - static_cast<unsigned>(static_cast<int>(xf_raw(x)) >> 1));
    for (int k = 0; k < 4; ++k) y = y * (1.5f - half * y * y);
    return y;
}

static float xf_invcos(float x) {
    if (-1.0f > x) return xf_bits(0xff7fffffu);
    if (x > 1.0f) return xf_bits(0x7f7fffffu);
    if (x != x) return 0.0f;
    const bool negative = 0.0f > x;
    if (negative) x = xf_bits(xf_raw(x) & 0x7fffffffu);
    const float r = xf_invtan(1.0f / xf_invsqrt(1.0f - x * x) / x);
    return negative ? xf_bits(0x40490fdbu) - r : r;
}

static float xf_invtan(float x) {
    if (x != x) return 0.0f;
    const float sign = x > 0.0f ? 1.0f : -1.0f;
    const float s = 1.0f / xf_invsqrt(xf_bits(xf_raw(x) & 0x7fffffffu));
    unsigned i = xf_place(s * 200.0f / 6.0f);
    if (i > 199u) i = 199u;
    float r;
    if (i == 199u) {
        float q = s * s / 494.0f;
        q = !(1.0f > q) ? 1.0f : 0.0f < q ? q : 0.0f;
        r = (1.0f - q) * xf_bits(xf_invtan_table[199]) + q * xf_bits(0x3fc90fdbu);
    } else {
        const float step = xf_bits(0x3cf6feb7u);
        const float f = (s - static_cast<float>(i) * step) / step;
        r = (1.0f - f) * xf_bits(xf_invtan_table[i]) + f * xf_bits(xf_invtan_table[i + 1u]);
    }
    return r * sign;
}

static string_t xs_concat(const string_t& a, const string_t& b) {
    string_t r = a;
    unsigned n = 0;
    while (n < 64 && r.data[n]) ++n;
    if (n == 64) return r;
    unsigned k = 0;
    for (; n + k < 63 && b.data[k]; ++k) r.data[n + k] = b.data[k];
    r.data[n + k] = 0;
    return r;
}

static unsigned xs_compare(const string_t& a, const string_t& b, bool exact) {
    for (unsigned n = 0;; ++n) {
        signed char c = static_cast<signed char>(a.data[n]), d = static_cast<signed char>(b.data[n]);
        if (c == 0 && d == 0) return 0u;
        if (!exact) {
            if (static_cast<unsigned char>(c - 0x41) <= 0x19) c = static_cast<signed char>(c + 0x20);
            if (static_cast<unsigned char>(d - 0x41) <= 0x19) d = static_cast<signed char>(d + 0x20);
        }
        if (c < d) return 0xffffffffu;
        if (c > d) return 1u;
    }
}

static unsigned xs_length(const string_t& s) {
    const unsigned char* p = reinterpret_cast<const unsigned char*>(s.data);
    unsigned n = 0;
    while (n < 64 && p[0] != 0) {
        unsigned step = 1;
        if ((p[0] & 0xf0) == 0xe0 && (p[1] & 0xc0) == 0x80 && (p[2] & 0xc0) == 0x80) step = 3;
        else if ((p[0] & 0xe0) == 0xc0 && (p[1] & 0xc0) == 0x80) step = 2;
        ++n;
        p += step;
    }
    return n;
}

static unsigned char xs_byte(const string_t& s, unsigned k) {
    return k < 64 ? static_cast<unsigned char>(s.data[k]) : 0;
}
static unsigned xs_utf8_step(const string_t& s, unsigned k) {
    const unsigned char c = xs_byte(s, k);
    if ((c & 0xf0) == 0xe0 && (xs_byte(s, k + 1) & 0xc0) == 0x80 && (xs_byte(s, k + 2) & 0xc0) == 0x80) return 3;
    if ((c & 0xe0) == 0xc0 && (xs_byte(s, k + 1) & 0xc0) == 0x80) return 2;
    return 1;
}
static string_t xs_substring(const string_t& s, unsigned start, unsigned count) {
    string_t r{};
    bool multibyte = false;
    for (unsigned k = 0; k < 64 && xs_byte(s, k) != 0 && !multibyte; ++k) multibyte = xs_utf8_step(s, k) > 1;
    if (multibyte) {
        unsigned taken = 0, out = 0, index = 0;
        for (unsigned k = 0; xs_byte(s, k) != 0; ++index) {
            const unsigned step = xs_utf8_step(s, k);
            if (index >= start && taken < count) {
                for (unsigned j = 0; j < step; ++j) r.data[out + j] = static_cast<char>(xs_byte(s, k + j));
                out += step;
                ++taken;
                r.data[out] = 0;
            }
            k += step;
        }
        return r;
    }
    unsigned end = start + 1u + count;
    if (end > 64) end = 64;
    const unsigned from = start > end ? end : start;
    const unsigned limit = end - from - 1u;
    unsigned n = 0;
    if (limit != 0)
        while (n < 63 && xs_byte(s, from + n) != 0) {
            r.data[n] = static_cast<char>(xs_byte(s, from + n));
            if (++n >= limit) break;
        }
    r.data[n] = 0;
    return r;
}

static string_t xs_upper(const string_t& s) {
    string_t r{};
    unsigned n = 0;
    for (; n < 63 && s.data[n]; ++n) {
        const unsigned char c = static_cast<unsigned char>(s.data[n]);
        r.data[n] = static_cast<char>(c - 0x61u <= 0x19u ? c - 0x20u : c);
    }
    r.data[n] = 0;
    return r;
}

static float sample_curve(const float* k, int n, float lo, float hi, float x) {
    if (x > hi) x = hi;
    if (lo > x) x = lo;
    int i = 0;
    while (i < n && x > k[i]) i += 6;
    if (i >= n) return k[n - 5];
    const int p = i - 6 < 0 ? 0 : i - 6;
    if (i == p) return k[p + 1];
    const float t = (x - k[p]) / (k[i] - k[p]), s = 1.0f - t;
    const float a = t * k[i + 1] + s * k[i + 3], b = t * k[i + 3] + s * k[p + 5], c = t * k[p + 5] + s * k[p + 1];
    const float d = a * t + s * b, e = c * s + b * t;
    return d * t + e * s;
}

static bool same_actor(const actor_var_t& a, const actor_var_t& b) {
    if (a.gamespace == -1 || b.gamespace == -1) return a.nodeid == b.nodeid;
    return a.gamespace == b.gamespace && a.idx == b.idx && a.genidx == b.genidx;
}

static void put_bytes(char*& p, const void* v, int n) { copy_bytes(p, v, n); p += n; }

static void put_i32(char*& p, int v) { put_bytes(p, &v, 4); }

static void put_u64(char*& p, u64 v) { put_bytes(p, &v, 8); }

static void put_i64(char*& p, i64 v) { put_bytes(p, &v, 8); }

static void put_text(char*& p, const char* s) {
    for (int n = 0; n < 63 && s[n] != 0; ++n) *p++ = s[n];
    *p++ = 0;
}

static int read_i32(const char* p) { int v; copy_bytes(&v, p, 4); return v; }

static u64 read_u64(const char* p) { u64 v; copy_bytes(&v, p, 8); return v; }

static i64 read_i64(const char* p) { i64 v; copy_bytes(&v, p, 8); return v; }

static void read_text(char* dst, const char* src) {
    int n = 0;
    for (; n < 63 && src[n] != 0; ++n) dst[n] = src[n];
    dst[n] = 0;
}

static const char* skip_text(const char* text) {
    const unsigned char* s = reinterpret_cast<const unsigned char*>(text);
    int points = 0;
    while (points < 64 && *s != 0) {
        int width = 1;
        if ((*s & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) width = 3;
        else if ((*s & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) width = 2;
        ++points;
        s += width;
    }
    return text + points + 1;
}

static int argument_size(u64 type) {
    switch (type) {
    case 0x41D2D429082A0919ULL: return 64;
    case 0xC8E8D0B1A899ECFEULL: case 0xC8C33E4828761FBCULL: case 0xC9B9CF7ABAD53918ULL: return 4;
    case 0xE32DC7C8DC8E48E2ULL: case 0x41D2D42417210812ULL: return 8;
    case 0xE32DC7C8DC8E48E3ULL: return 12;
    case 0xE32DC7C8DC8E48E4ULL: case 0x24E280163DF68B68ULL: return 16;
    case 0xC8C33E483C7F1FB7ULL: return 1;
    case 0xE32DC7DBDA9B4BA2ULL: return 24;
    case 0x1EF60D6CAA3AE73AULL: return 32;
    case 0xe0b944dde1e8c893ULL: return 8;
    default: return 0;
    }
}

template <class T, class R> void Shuffle(T* a, int n, R& randfn) {
    for (int i = n - 1; i > 0; --i) {
        const int j = static_cast<int>(randfn() % static_cast<unsigned>(i + 1));
        const T x = a[j];
        a[j] = a[i];
        a[i] = x;
    }
}
