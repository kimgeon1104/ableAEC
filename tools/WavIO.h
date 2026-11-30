#pragma once
// Minimal WAV reader / writer shared by the offline tools (aec_wav, voice_wav).
// Reads PCM 16/24/32-bit and 32-bit float; writes mono 32-bit float.

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace wavio
{
struct Wav
{
    int sampleRate = 0;
    int channels = 0;
    std::vector<std::vector<float>> data; // [channel][sample]
};

inline uint32_t rd32 (const unsigned char* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t) p[3] << 24); }
inline uint16_t rd16 (const unsigned char* p) { return (uint16_t) (p[0] | (p[1] << 8)); }

inline bool readWav (const std::string& path, Wav& w)
{
    std::ifstream f (path, std::ios::binary);
    if (! f) { std::fprintf (stderr, "cannot open %s\n", path.c_str()); return false; }
    std::vector<unsigned char> b ((std::istreambuf_iterator<char> (f)), std::istreambuf_iterator<char>());
    if (b.size() < 12 || std::memcmp (b.data(), "RIFF", 4) != 0 || std::memcmp (b.data() + 8, "WAVE", 4) != 0)
    {
        std::fprintf (stderr, "%s: not a RIFF/WAVE file\n", path.c_str());
        return false;
    }
    int format = 0, bits = 0;
    size_t pos = 12;
    const unsigned char* pcm = nullptr;
    size_t pcmBytes = 0;
    while (pos + 8 <= b.size())
    {
        const uint32_t len = rd32 (&b[pos + 4]);
        const unsigned char* c = &b[pos + 8];
        if (std::memcmp (&b[pos], "fmt ", 4) == 0)
        {
            format = rd16 (c);
            w.channels = rd16 (c + 2);
            w.sampleRate = (int) rd32 (c + 4);
            bits = rd16 (c + 14);
            if (format == 0xFFFE && len >= 26) format = rd16 (c + 24); // WAVE_FORMAT_EXTENSIBLE
        }
        else if (std::memcmp (&b[pos], "data", 4) == 0)
        {
            pcm = c;
            pcmBytes = std::min<size_t> (len, b.size() - (pos + 8));
        }
        pos += 8 + len + (len & 1);
    }
    if (pcm == nullptr || w.channels <= 0 || ! ((format == 1 && (bits == 16 || bits == 24 || bits == 32)) || (format == 3 && bits == 32)))
    {
        std::fprintf (stderr, "%s: unsupported WAV (format %d, %d bit)\n", path.c_str(), format, bits);
        return false;
    }
    const int bps = bits / 8;
    const size_t frames = pcmBytes / (size_t) (bps * w.channels);
    w.data.assign ((size_t) w.channels, std::vector<float> (frames));
    for (size_t i = 0; i < frames; ++i)
        for (int ch = 0; ch < w.channels; ++ch)
        {
            const unsigned char* p = pcm + (i * (size_t) w.channels + (size_t) ch) * (size_t) bps;
            float v;
            if (format == 3) { std::memcpy (&v, p, 4); }
            else if (bits == 16) v = (int16_t) rd16 (p) / 32768.0f;
            else if (bits == 24) v = (float) ((int32_t) ((p[0] << 8) | (p[1] << 16) | ((uint32_t) p[2] << 24)) >> 8) / 8388608.0f;
            else v = (float) ((int32_t) rd32 (p) / 2147483648.0);
            w.data[(size_t) ch][i] = v;
        }
    return true;
}

inline bool writeWav (const std::string& path, const std::vector<float>& x, int sampleRate)
{
    std::ofstream f (path, std::ios::binary);
    if (! f) return false;
    auto u32 = [&] (uint32_t v) { f.write (reinterpret_cast<const char*> (&v), 4); };
    auto u16 = [&] (uint16_t v) { f.write (reinterpret_cast<const char*> (&v), 2); };
    const uint32_t dataBytes = (uint32_t) (x.size() * 4);
    f.write ("RIFF", 4); u32 (36 + dataBytes); f.write ("WAVE", 4);
    f.write ("fmt ", 4); u32 (16); u16 (3); u16 (1); u32 ((uint32_t) sampleRate); u32 ((uint32_t) sampleRate * 4); u16 (4); u16 (32);
    f.write ("data", 4); u32 (dataBytes);
    f.write (reinterpret_cast<const char*> (x.data()), (std::streamsize) dataBytes);
    return (bool) f;
}
} // namespace wavio
