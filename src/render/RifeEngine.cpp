#include "render/RifeEngine.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <sstream>

#include "allocator.h"
#include "command.h"
#include "gpu.h"
#include "net.h"
#include "rife_warp.h"

#include "app/resource.h"
#include "util/Log.h"
#include "util/Threading.h"

namespace pv {
namespace {

bool ResourceBytes(int id, const unsigned char*& data, size_t& size)
{
    HMODULE mod = GetModuleHandleW(nullptr);
    HRSRC res = FindResourceW(mod, MAKEINTRESOURCEW(id), MAKEINTRESOURCEW(10) /* RT_RCDATA */);
    HGLOBAL h = res ? LoadResource(mod, res) : nullptr;
    data = h ? static_cast<const unsigned char*>(LockResource(h)) : nullptr;
    size = res ? SizeofResource(mod, res) : 0;
    return data && size;
}

// The network's last layers are: out = warp(A, flow[0..1]) * sigmoid(m) + warp(B, flow[2..3]) * (1 - sigmoid(m)).
// PassView stops before them (it does that part itself at full resolution): find the flow blob (cut
// in two by Crop layers feeding the last two rife.Warp layers) and the mask blob (the last Sigmoid's input).
bool FindBlobs(const std::string& param, std::string& flow, std::string& mask)
{
    std::istringstream in(param);
    std::string line;
    std::vector<std::vector<std::string>> layers;
    while (std::getline(in, line)) {
        std::istringstream ss(line);
        std::vector<std::string> t;
        std::string w;
        while (ss >> w) t.push_back(w);
        if (t.size() >= 4) layers.push_back(std::move(t));
    }
    auto count = [](const std::string& s) { return std::atoi(s.c_str()); };
    std::string warpFlowIn;
    for (const auto& t : layers) {
        const int nin = count(t[2]);
        if (t[0] == "Sigmoid" && nin == 1 && t.size() > 4) mask = t[4];
        if (t[0] == "rife.Warp" && nin == 2 && t.size() > 5) warpFlowIn = t[5];
    }
    for (const auto& t : layers) {
        const int nin = count(t[2]);
        if (t[0] == "Crop" && nin == 1 && t.size() > 5 && t[5] == warpFlowIn) flow = t[4];
    }
    // Inputs may come through Split layers: go back to the blob that was split.
    auto unsplit = [&](std::string& blob) {
        for (const auto& t : layers) {
            if (t[0] != "Split") continue;
            const int nin = count(t[2]), nout = count(t[3]);
            for (int o = 0; o < nout && 4 + nin + o < static_cast<int>(t.size()); ++o)
                if (t[4 + nin + o] == blob) blob = t[4];
        }
    };
    unsplit(flow);
    unsplit(mask);
    return !flow.empty() && !mask.empty() && flow != mask;
}

} // namespace

void RifeEngine::UseModelFiles(const std::string& dir, uint32_t padding)
{
    modelDir_ = dir;
    padding_ = std::max(32u, padding);
}

void RifeEngine::WorkSize(uint32_t width, uint32_t height, uint32_t& w, uint32_t& h) const
{
    w = std::min(width, maxWidth_.load());
    h = std::max(1u, static_cast<uint32_t>(std::lround(double(height) * w / std::max(1u, width))));
}

void RifeEngine::Start(const std::string& preferredGpu)
{
    if (state_.load() != State::Off) return;
    if (thread_.joinable()) thread_.join();
    stop_ = false;
    state_ = State::Loading;
    thread_ = std::thread([this, preferredGpu] { Run(preferredGpu); });
}

void RifeEngine::Stop()
{
    {
        std::lock_guard lock(mutex_);
        stop_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    if (state_.load() != State::Failed) state_ = State::Off;
}

std::string RifeEngine::Description() const
{
    std::lock_guard lock(mutex_);
    return description_;
}

void RifeEngine::Submit(Job job)
{
    {
        std::lock_guard lock(mutex_);
        job_ = std::move(job);
        hasJob_ = true;
    }
    cv_.notify_all();
}

bool RifeEngine::Take(uint64_t id, Result& out, double maxWaitMs)
{
    std::unique_lock lock(mutex_);
    const auto ready = [&] { return hasResult_ && result_.id == id; };
    if (!ready()) {
        // Not there yet: wait, unless the job is not even queued or running any more.
        cv_.wait_for(lock, std::chrono::duration<double, std::milli>(maxWaitMs), [&] { return ready() || stop_.load(); });
        if (!ready()) return false;
    }
    out = std::move(result_);
    hasResult_ = false;
    return true;
}

void RifeEngine::Fail(const std::string& reason)
{
    {
        std::lock_guard lock(mutex_);
        description_ = reason;
    }
    log::Warn("RIFE indisponible: {} (pas d'images générées)", reason);
    state_ = State::Failed;
    cv_.notify_all();
}

void RifeEngine::Run(std::string preferredGpu)
{
    SetCurrentThreadName(L"PassView RIFE");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    const auto t0 = std::chrono::steady_clock::now();

    if (ncnn::create_gpu_instance() != 0 || ncnn::get_gpu_count() <= 0) {
        ncnn::destroy_gpu_instance();
        Fail("aucune carte graphique compatible Vulkan");
        return;
    }
    // The GPU that draws the picture if Vulkan lists it, else ncnn's choice (a dedicated card first).
    int gpu = ncnn::get_default_gpu_index();
    for (int i = 0; i < ncnn::get_gpu_count(); ++i) {
        const std::string name = ncnn::get_gpu_info(i).device_name();
        if (!preferredGpu.empty() && (preferredGpu.find(name) != std::string::npos || name.find(preferredGpu) != std::string::npos)) {
            gpu = i;
            break;
        }
    }
    const ncnn::GpuInfo& info = ncnn::get_gpu_info(gpu);
    const std::string gpuName = info.device_name();
    if (info.type() == 3) { // a software (CPU) Vulkan driver: far too slow
        ncnn::destroy_gpu_instance();
        Fail("pas de carte graphique Vulkan (seulement un pilote logiciel)");
        return;
    }
    ncnn::VulkanDevice* vkdev = ncnn::get_gpu_device(gpu);
    if (!vkdev) {
        ncnn::destroy_gpu_instance();
        Fail("impossible d'ouvrir " + gpuName + " en Vulkan");
        return;
    }

    {
        // The model is embedded in PassView.exe (resources IDR_RIFE_PARAM / IDR_RIFE_MODEL).
        const unsigned char* paramData = nullptr;
        const unsigned char* modelData = nullptr;
        size_t paramSize = 0, modelSize = 0;
        std::string paramFile, modelFile; // tools: UseModelFiles()
        if (!modelDir_.empty()) {
            auto readAll = [](const std::string& path, std::string& out) {
                std::ifstream f(path, std::ios::binary);
                out.assign(std::istreambuf_iterator<char>(f), {});
                return !out.empty();
            };
            if (readAll(modelDir_ + "/flownet.param", paramFile) && readAll(modelDir_ + "/flownet.bin", modelFile)) {
                paramData = reinterpret_cast<const unsigned char*>(paramFile.data());
                paramSize = paramFile.size();
                modelData = reinterpret_cast<const unsigned char*>(modelFile.data());
                modelSize = modelFile.size();
            }
        } else {
            ResourceBytes(IDR_RIFE_PARAM, paramData, paramSize);
            ResourceBytes(IDR_RIFE_MODEL, modelData, modelSize);
        }
        if (!paramData || !paramSize || !modelData || !modelSize) {
            ncnn::destroy_gpu_instance();
            Fail("modèle RIFE absent de l'exécutable");
            return;
        }
        const std::string param(reinterpret_cast<const char*>(paramData), paramSize);
        // ncnn keeps pointers into the weights: give it an aligned copy that lives as long as the network.
        std::vector<float> weights((modelSize + sizeof(float) - 1) / sizeof(float));
        std::memcpy(weights.data(), modelData, modelSize);
        std::string flowBlob, maskBlob;

        ncnn::VkBlobAllocator blobAllocator(vkdev, 64u << 20);
        ncnn::VkStagingAllocator stagingAllocator(vkdev);
        ncnn::Net net;
        net.opt.use_vulkan_compute = true;
        net.opt.use_fp16_packed = true;
        net.opt.use_fp16_storage = true;
        net.opt.use_fp16_arithmetic = false; // as rife-ncnn-vulkan: fp16 math costs quality, not time here
        net.opt.use_int8_storage = false;
        net.opt.num_threads = 1;
        net.set_vulkan_device(vkdev);
        net.register_custom_layer("rife.Warp", RifeWarp_layer_creator);

        bool ok = FindBlobs(param, flowBlob, maskBlob) && net.load_param_mem(param.c_str()) == 0 &&
                  net.load_model(reinterpret_cast<const unsigned char*>(weights.data())) == modelSize;
        if (!ok) {
            net.clear();
            ncnn::destroy_gpu_instance();
            Fail("modèle RIFE illisible");
            return;
        }

        ncnn::Option opt = net.opt;
        opt.blob_vkallocator = &blobAllocator;
        opt.workspace_vkallocator = &blobAllocator;
        opt.staging_vkallocator = &stagingAllocator;

        // One inference: two pictures in, flow + mask out, all in one GPU submission.
        const bool half = opt.use_fp16_storage || opt.use_fp16_packed; // ncnn turns these off on GPUs without fp16
        ncnn::Mat ts; // the "when" input: a plane of 0.5 (halfway between A and B), kept between pictures
        auto infer = [&](const Job& job, Result& res) -> bool {
            const int wp = static_cast<int>(Padded(job.width)), hp = static_cast<int>(Padded(job.height));
            const size_t plane = size_t(wp) * hp;
            if (job.a.size() != plane * 3 || job.b.size() != plane * 3) return false;
            // The pictures already are what the network takes: planar, padded, fp16. With a padded width
            // the planes follow each other with no gap, so ncnn can read them where they are.
            ncnn::Mat in[2] = {ncnn::Mat(wp, hp, 3, const_cast<uint16_t*>(job.a.data()), 2u),
                               ncnn::Mat(wp, hp, 3, const_cast<uint16_t*>(job.b.data()), 2u)};
            if (in[0].cstep != plane) return false;
            if (ts.w != wp || ts.h != hp) {
                ts.create(wp, hp, 1, static_cast<size_t>(half ? 2u : 4u));
                if (half) {
                    std::fill_n(static_cast<uint16_t*>(ts.data), plane, ncnn::float32_to_float16(0.5f));
                } else {
                    ts.fill(0.5f);
                }
            }
            if (!half) { // a GPU without fp16 storage: the network wants plain floats
                for (ncnn::Mat& m : in) {
                    ncnn::Mat f;
                    ncnn::cast_float16_to_float32(m, f, opt);
                    m = f;
                }
            }
            ncnn::Mat outFlow, outMask;
            {
                ncnn::VkCompute cmd(vkdev);
                ncnn::VkMat gIn[3], gFlow, gMask, gFlow1, gMask1;
                // record_upload converts to the network's layout on the GPU (and casts on integrated GPUs).
                cmd.record_upload(in[0], gIn[0], opt);
                cmd.record_upload(in[1], gIn[1], opt);
                cmd.record_upload(ts, gIn[2], opt);
                ncnn::Extractor ex = net.create_extractor();
                ex.set_blob_vkallocator(&blobAllocator);
                ex.set_workspace_vkallocator(&blobAllocator);
                ex.set_staging_vkallocator(&stagingAllocator);
                ex.input("in0", gIn[0]);
                ex.input("in1", gIn[1]);
                ex.input("in2", gIn[2]);
                if (ex.extract(flowBlob.c_str(), gFlow, cmd) != 0 || ex.extract(maskBlob.c_str(), gMask, cmd) != 0) return false;
                // Back to one value per element (planar) on the GPU, then a plain copy: the results stay
                // in the network's own format (fp16 on almost every GPU), with no conversion on the CPU.
                vkdev->convert_packing(gFlow, gFlow1, 1, cmd, opt);
                vkdev->convert_packing(gMask, gMask1, 1, cmd, opt);
                cmd.record_clone(gFlow1, outFlow, opt);
                cmd.record_clone(gMask1, outMask, opt);
                if (cmd.submit_and_wait() != 0) return false;
            }
            if (outFlow.elempack != 1 || outMask.elempack != 1 || outFlow.w != wp || outFlow.h != hp || outFlow.c < 4 ||
                outMask.w != wp || outMask.h != hp || outMask.c < 1)
                return false;
            if (outFlow.elemsize == 4u) { // a GPU without fp16 storage
                ncnn::Mat flow16, mask16;
                ncnn::cast_float32_to_float16(outFlow, flow16, opt);
                ncnn::cast_float32_to_float16(outMask, mask16, opt);
                outFlow = flow16;
                outMask = mask16;
            }
            if (outFlow.elemsize != 2u || outFlow.cstep != plane || outMask.elemsize != 2u) return false;
            res.id = job.id;
            res.width = job.width;
            res.height = job.height;
            const auto* flow = static_cast<const uint16_t*>(outFlow.data);
            const auto* mask = static_cast<const uint16_t*>(outMask.data);
            res.flow.assign(flow, flow + plane * 4);
            res.mask.assign(mask, mask + plane);
            return true;
        };

        // Warm-up at 1080p's work size: compiles the GPU shaders now rather than on the first game picture.
        {
            Job warm;
            WorkSize(1920, 1080, warm.width, warm.height);
            warm.a.assign(size_t(Padded(warm.width)) * Padded(warm.height) * 3, 0);
            warm.b = warm.a;
            Result r;
            ok = infer(warm, r);
            const auto t1 = std::chrono::steady_clock::now();
            if (ok) ok = infer(warm, r);
            const float ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t1).count();
            if (!ok) {
                net.clear();
                blobAllocator.clear();
                stagingAllocator.clear();
                ncnn::destroy_gpu_instance();
                Fail("RIFE ne s'exécute pas sur " + gpuName);
                return;
            }
            averageMs_ = ms;
            log::Info("RIFE prêt sur {} en {:.0f} ms ({}x{} : {:.1f} ms par image)", gpuName,
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(), warm.width,
                warm.height, ms);
        }
        {
            std::lock_guard lock(mutex_);
            description_ = gpuName;
        }
        state_ = State::Ready;

        // Job loop.
        for (;;) {
            Job job;
            {
                std::unique_lock lock(mutex_);
                cv_.wait(lock, [&] { return hasJob_ || stop_.load(); });
                if (stop_) break;
                job = std::move(job_);
                hasJob_ = false;
            }
            const auto s = std::chrono::steady_clock::now();
            Result r;
            if (!infer(job, r)) {
                log::Warn("RIFE: échec du calcul d'une image ({}x{})", job.width, job.height);
                continue;
            }
            r.ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - s).count();
            averageMs_ = averageMs_.load() * 0.9f + r.ms * 0.1f;
            {
                std::lock_guard lock(mutex_);
                result_ = std::move(r);
                hasResult_ = true;
            }
            cv_.notify_all();
        }
        net.clear();
        blobAllocator.clear();
        stagingAllocator.clear();
    }
    ncnn::destroy_gpu_instance();
}

} // namespace pv
