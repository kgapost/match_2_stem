// nam_render: plays raw audio through a NAM model. Used by scan_library.py.
//   nam_render model.nam rate in1.f32 out1.f32 [in2.f32 out2.f32 ...]
// Audio files are mono 32-bit floats without a header.
#include <algorithm>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <vector>

#include "NAM/get_dsp.h"

int wmain(int argc, wchar_t** argv)
{
    if (argc < 5 || argc % 2 == 0)
    {
        std::fputs("usage: nam_render model.nam rate in.f32 out.f32 [in out ...]\n", stderr);
        return 2;
    }

    try
    {
        constexpr int block = 2048;
        const double rate = std::stod(std::wstring(argv[2]));
        auto model = nam::get_dsp(std::filesystem::path(argv[1]));
        if (model == nullptr || model->NumInputChannels() != 1 || model->NumOutputChannels() < 1)
            throw std::runtime_error("only models with a mono input are supported");

        std::vector<std::vector<float>> outs((size_t) model->NumOutputChannels(), std::vector<float>(block));
        std::vector<float*> outPtrs;
        for (auto& o : outs)
            outPtrs.push_back(o.data());

        for (int a = 3; a + 1 < argc; a += 2)
        {
            std::ifstream in(std::filesystem::path(argv[a]), std::ios::binary | std::ios::ate);
            if (! in)
                throw std::runtime_error("cannot open the input audio");
            std::vector<float> x((size_t) in.tellg() / sizeof(float));
            in.seekg(0);
            in.read(reinterpret_cast<char*>(x.data()), (std::streamsize) (x.size() * sizeof(float)));

            model->Reset(rate, block);
            for (size_t pos = 0; pos < x.size(); pos += block)
            {
                const int n = (int) std::min<size_t>(block, x.size() - pos);
                float* inPtr = x.data() + pos;
                model->process(&inPtr, outPtrs.data(), n);
                std::copy_n(outs[0].data(), n, x.data() + pos);
            }

            std::ofstream out(std::filesystem::path(argv[a + 1]), std::ios::binary);
            out.write(reinterpret_cast<const char*>(x.data()), (std::streamsize) (x.size() * sizeof(float)));
            if (! out)
                throw std::runtime_error("cannot write the output audio");
        }
        return 0;
    }
    catch (const std::exception& e)
    {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
