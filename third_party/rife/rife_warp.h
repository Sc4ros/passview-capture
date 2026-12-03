// RIFE's custom "rife.Warp" layer for ncnn (backward warp of an image by a flow field).
// From rife-ncnn-vulkan by nihui (MIT, see LICENSE), unchanged except: the pack8 shader is gone
// (current ncnn no longer packs by 8) and the layer is renamed RifeWarp.
#pragma once

#include <vector>

#include "layer.h"
#include "pipeline.h"

class RifeWarp : public ncnn::Layer
{
public:
    RifeWarp();
    int create_pipeline(const ncnn::Option& opt) override;
    int destroy_pipeline(const ncnn::Option& opt) override;
    int forward(const std::vector<ncnn::Mat>& bottom_blobs, std::vector<ncnn::Mat>& top_blobs, const ncnn::Option& opt) const override;
    int forward(const std::vector<ncnn::VkMat>& bottom_blobs, std::vector<ncnn::VkMat>& top_blobs, ncnn::VkCompute& cmd,
        const ncnn::Option& opt) const override;

private:
    ncnn::Pipeline* pipeline_warp;
    ncnn::Pipeline* pipeline_warp_pack4;
};

ncnn::Layer* RifeWarp_layer_creator(void* userdata);
