// RIFE's custom "rife.Warp" layer for ncnn. From rife-ncnn-vulkan by nihui (MIT, see LICENSE).

#include "rife_warp.h"

#include <algorithm>
#include <cmath>

#include "gpu.h"

#include "warp.comp.hex.h"
#include "warp_pack4.comp.hex.h"

using namespace ncnn;

Layer* RifeWarp_layer_creator(void* /*userdata*/)
{
    return new RifeWarp;
}

RifeWarp::RifeWarp()
{
    support_vulkan = true;
    pipeline_warp = 0;
    pipeline_warp_pack4 = 0;
}

int RifeWarp::create_pipeline(const Option& opt)
{
    if (!vkdev) return 0;

    std::vector<vk_specialization_type> specializations;

    // pack1
    {
        static std::vector<uint32_t> spirv;
        static ncnn::Mutex lock;
        {
            ncnn::MutexLockGuard guard(lock);
            if (spirv.empty()) compile_spirv_module(warp_comp_data, sizeof(warp_comp_data), opt, spirv);
        }
        pipeline_warp = new Pipeline(vkdev);
        pipeline_warp->set_optimal_local_size_xyz();
        pipeline_warp->create(spirv.data(), spirv.size() * 4, specializations);
    }

    // pack4
    {
        static std::vector<uint32_t> spirv;
        static ncnn::Mutex lock;
        {
            ncnn::MutexLockGuard guard(lock);
            if (spirv.empty()) compile_spirv_module(warp_pack4_comp_data, sizeof(warp_pack4_comp_data), opt, spirv);
        }
        pipeline_warp_pack4 = new Pipeline(vkdev);
        pipeline_warp_pack4->set_optimal_local_size_xyz();
        pipeline_warp_pack4->create(spirv.data(), spirv.size() * 4, specializations);
    }
    return 0;
}

int RifeWarp::destroy_pipeline(const Option& /*opt*/)
{
    delete pipeline_warp;
    pipeline_warp = 0;
    delete pipeline_warp_pack4;
    pipeline_warp_pack4 = 0;
    return 0;
}

int RifeWarp::forward(const std::vector<Mat>& bottom_blobs, std::vector<Mat>& top_blobs, const Option& /*opt*/) const
{
    const Mat& image_blob = bottom_blobs[0];
    const Mat& flow_blob = bottom_blobs[1];

    const int w = image_blob.w;
    const int h = image_blob.h;
    const int channels = image_blob.c;

    Mat& top_blob = top_blobs[0];
    top_blob.create(w, h, channels);
    if (top_blob.empty()) return -100;

    for (int q = 0; q < channels; q++) {
        float* outptr = top_blob.channel(q);
        const Mat image = image_blob.channel(q);
        const float* fxptr = flow_blob.channel(0);
        const float* fyptr = flow_blob.channel(1);
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                const float sample_x = x + *fxptr++;
                const float sample_y = y + *fyptr++;
                int x0 = static_cast<int>(std::floor(sample_x));
                int y0 = static_cast<int>(std::floor(sample_y));
                int x1 = x0 + 1;
                int y1 = y0 + 1;
                x0 = std::min(std::max(x0, 0), w - 1);
                y0 = std::min(std::max(y0, 0), h - 1);
                x1 = std::min(std::max(x1, 0), w - 1);
                y1 = std::min(std::max(y1, 0), h - 1);
                const float alpha = sample_x - x0;
                const float beta = sample_y - y0;
                const float v4 = image.row(y0)[x0] * (1 - alpha) + image.row(y0)[x1] * alpha;
                const float v5 = image.row(y1)[x0] * (1 - alpha) + image.row(y1)[x1] * alpha;
                *outptr++ = v4 * (1 - beta) + v5 * beta;
            }
        }
    }
    return 0;
}

int RifeWarp::forward(const std::vector<VkMat>& bottom_blobs, std::vector<VkMat>& top_blobs, VkCompute& cmd,
    const Option& opt) const
{
    const VkMat& image_blob = bottom_blobs[0];
    const VkMat& flow_blob = bottom_blobs[1];

    VkMat& top_blob = top_blobs[0];
    top_blob.create(image_blob.w, image_blob.h, image_blob.c, image_blob.elemsize, image_blob.elempack, opt.blob_vkallocator);
    if (top_blob.empty()) return -100;

    std::vector<VkMat> bindings(3);
    bindings[0] = image_blob;
    bindings[1] = flow_blob;
    bindings[2] = top_blob;

    std::vector<vk_constant_type> constants(4);
    constants[0].i = top_blob.w;
    constants[1].i = top_blob.h;
    constants[2].i = top_blob.c;
    constants[3].i = static_cast<int>(top_blob.cstep);

    cmd.record_pipeline(image_blob.elempack == 4 ? pipeline_warp_pack4 : pipeline_warp, bindings, constants, top_blob);
    return 0;
}
