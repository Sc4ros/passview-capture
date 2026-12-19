#include "render/RifeEngine.h"

#include <windows.h>
#include <emmintrin.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <sstream>
#include <utility>

#include "allocator.h"
#include "command.h"
#include "gpu.h"
#include "net.h"
#include "rife_warp.h"

#include "app/resource.h"
#include "util/Log.h"
#include "util/Threading.h"
#include "util/Time.h"

namespace pv {
namespace {

// Copies half floats, turning infinities and NaNs (exponent bits all set) into 0. Returns how many there were.
size_t CopyFinite(const uint16_t* src, size_t n, std::vector<uint16_t>& dst)
{
    dst.resize(n);
    uint16_t* d = dst.data();
    size_t bad = 0, i = 0;
    const __m128i expBits = _mm_set1_epi16(0x7C00);
    for (; i + 8 <= n; i += 8) {
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i));
        const __m128i hit = _mm_cmpeq_epi16(_mm_and_si128(v, expBits), expBits);
        if (const int m = _mm_movemask_epi8(hit)) {
            bad += static_cast<size_t>(std::popcount(static_cast<unsigned>(m))) / 2;
            v = _mm_andnot_si128(hit, v);
        }
        _mm_storeu_si128(reinterpret_cast<__m128i*>(d + i), v);
    }
    for (; i < n; ++i) {
        const bool b = (src[i] & 0x7C00) == 0x7C00;
        bad += b;
        d[i] = b ? 0 : src[i];
    }
    return bad;
}

} // namespace
namespace {

const char* VendorName(uint32_t vendor)
{
    switch (vendor) {
    case 0x10DE: return "NVIDIA";
    case 0x1002: return "AMD";
    case 0x8086: return "Intel";
    default: return "autre";
    }
}

// The driver's version as its maker numbers it ("591.44" for NVIDIA, "101.6130" for Intel on Windows).
std::string DriverVersion(uint32_t vendor, uint32_t v)
{
    if (vendor == 0x10DE) return std::format("{}.{:02}", v >> 22, (v >> 14) & 0xFF);
    if (vendor == 0x8086) return std::format("{}.{}", v >> 14, v & 0x3FFF);
    return std::format("{}.{}.{}", (v >> 22) & 0x7F, (v >> 12) & 0x3FF, v & 0xFFF);
}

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

void RifeEngine::Submit(Job& job) { Push(job, true); }

void RifeEngine::Queue(Job& job) { Push(job, false); }

void RifeEngine::Push(Job& job, bool replace)
{
    {
        std::lock_guard lock(mutex_);
        if (replace) jobCount_ = 0;
        if (jobCount_ == kQueue) { // full: the oldest goes (to the spare end), its memory comes back in `job`
            std::rotate(jobs_.begin(), jobs_.begin() + 1, jobs_.end());
            --jobCount_;
        }
        std::swap(jobs_[jobCount_++], job);
    }
    cv_.notify_all();
}

int RifeEngine::FindResult(uint64_t id) const
{
    for (int i = 0; i < kQueue; ++i)
        if (hasResult_[i] && results_[i].id == id) return i;
    return -1;
}

bool RifeEngine::Take(uint64_t id, Result& out, double maxWaitMs)
{
    std::unique_lock lock(mutex_);
    int i = FindResult(id);
    if (i < 0) {
        // Not there yet: wait, unless the job is not even queued or running any more.
        cv_.wait_for(lock, std::chrono::duration<double, std::milli>(maxWaitMs),
            [&] { return (i = FindResult(id)) >= 0 || stop_.load(); });
        if (i < 0) return false;
    }
    std::swap(out, results_[i]);
    hasResult_[i] = false;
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
    // What the GPU offers RIFE (testers on another GPU than the developer's find it in the log).
    log::Info("RIFE: Vulkan sur {} ({}, pilote {}{}) | fp16 : {} | matrices coopératives : {} | sous-groupes de {}",
        gpuName, VendorName(info.vendor_id()), DriverVersion(info.vendor_id(), info.driver_version()),
        info.type() == 1 ? ", intégrée" : "", info.support_fp16_storage() ? "oui" : "non",
        info.support_cooperative_matrix() ? "oui" : "non", info.subgroup_size());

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
        // Plain convolutions rather than Winograd's: 0.6 ms less per picture at 960x540 on an RX 9060 XT
        // (10.1 against 10.7 ms of GPU work), the same in-betweens within 0.01 dB.
        net.opt.use_winograd_convolution = false;
        // Tools only (fgtest): other choices, to compare them on a GPU.
        if (netOptions_.winograd >= 0) net.opt.use_winograd_convolution = netOptions_.winograd != 0;
        if (netOptions_.fp16Arithmetic >= 0) net.opt.use_fp16_arithmetic = netOptions_.fp16Arithmetic != 0;
        if (netOptions_.cooperativeMatrix >= 0) net.opt.use_cooperative_matrix = netOptions_.cooperativeMatrix != 0;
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

        // One inference: two pictures in, flow + mask out, all in one GPU submission. Recording its
        // ~300 GPU commands takes the CPU 2-3 ms, so it is done ahead, while waiting for the next
        // pictures (Prepare); Infer then only has to copy them in and start the GPU.
        struct Prepared {
            int wp = 0, hp = 0; // plane size it was recorded for
            std::unique_ptr<ncnn::VkCompute> cmd;
            // Where the two pictures and the "when" plane go (memory the CPU writes and the GPU reads).
            ncnn::VkMat staging[3];
            float timestep = 0.5f; // what the "when" plane holds
            ncnn::Mat outFlow, outMask;
        };
        std::unique_ptr<Prepared> prepared;
        const bool half = opt.use_fp16_storage || opt.use_fp16_packed; // ncnn turns these off on GPUs without fp16
        // The "when" input (in2): a plane holding the in-between's moment, 0.5 = halfway between A and B.
        auto fillTimestep = [&](ncnn::VkMat& st, size_t plane, float t) {
            if (half) std::fill_n(static_cast<uint16_t*>(st.mapped_ptr()), plane, ncnn::float32_to_float16(t));
            else std::fill_n(static_cast<float*>(st.mapped_ptr()), plane, t);
            stagingAllocator.flush(st.data);
        };
        // The results land in the same memory every time rather than in freshly allocated pages.
        ncnn::UnlockedPoolAllocator resultAllocator;
        ncnn::Option optResult = opt;
        optResult.blob_allocator = &resultAllocator;

        auto prepare = [&](int wp, int hp) -> bool {
            prepared.reset(); // first: gives its buffers back to the allocators
            auto pr = std::make_unique<Prepared>();
            const size_t plane = size_t(wp) * hp;
            pr->wp = wp;
            pr->hp = hp;
            pr->cmd = std::make_unique<ncnn::VkCompute>(vkdev);
            ncnn::VkCompute& cmd = *pr->cmd;
            ncnn::VkMat gIn[3], gFlow, gMask, gFlow1, gMask1;
            // The pictures: what VkCompute::record_upload does, minus the copy of the pixels, done in
            // infer() (conversion to the network's layout on the GPU, with a cast on integrated GPUs).
            const int castTo = vkdev->info.type() == 0 ? 0 : half ? 2 : 1;
            for (int i = 0; i < 2; ++i) {
                ncnn::VkMat& st = pr->staging[i];
                st.create(wp, hp, 3, static_cast<size_t>(half ? 2u : 4u), &stagingAllocator);
                if (st.empty() || st.cstep != plane || !st.mapped_ptr()) return false;
                st.data->access_flags = VK_ACCESS_HOST_WRITE_BIT;
                st.data->stage_flags = VK_PIPELINE_STAGE_HOST_BIT;
                vkdev->convert_packing(st, gIn[i], 1, castTo, cmd, opt);
            }
            {
                // The "when" plane, as VkCompute::record_upload would send it (same staging memory, same
                // conversion), but in memory of its own that infer() rewrites when a job asks for
                // another moment than halfway.
                ncnn::VkMat& st = pr->staging[2];
                st.create(wp, hp, 1, static_cast<size_t>(half ? 2u : 4u), &stagingAllocator);
                if (st.empty() || st.cstep != plane || !st.mapped_ptr()) return false;
                fillTimestep(st, plane, 0.5f);
                pr->timestep = 0.5f;
                st.data->access_flags = VK_ACCESS_HOST_WRITE_BIT;
                st.data->stage_flags = VK_PIPELINE_STAGE_HOST_BIT;
                vkdev->convert_packing(st, gIn[2], 1, castTo, cmd, opt);
            }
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
            cmd.record_clone(gFlow1, pr->outFlow, optResult);
            cmd.record_clone(gMask1, pr->outMask, optResult);
            prepared = std::move(pr);
            return true;
        };

        auto infer = [&](const Job& job, Result& res) -> bool {
            const int wp = static_cast<int>(Padded(job.width)), hp = static_cast<int>(Padded(job.height));
            const size_t plane = size_t(wp) * hp;
            if (job.a.size() != plane * 3 || job.b.size() != plane * 3) return false;
            if ((!prepared || prepared->wp != wp || prepared->hp != hp) && !prepare(wp, hp)) return false;
            const std::unique_ptr<Prepared> pr = std::move(prepared); // used once
            // The pictures already are what the network takes: planar, padded, fp16.
            const std::vector<uint16_t>* pictures[2] = {&job.a, &job.b};
            for (int i = 0; i < 2; ++i) {
                void* dst = pr->staging[i].mapped_ptr();
                if (half) {
                    std::memcpy(dst, pictures[i]->data(), plane * 3 * sizeof(uint16_t));
                } else { // a GPU without fp16 storage: the network wants plain floats
                    const ncnn::Mat m(wp, hp, 3, const_cast<uint16_t*>(pictures[i]->data()), 2u);
                    ncnn::Mat f;
                    ncnn::cast_float16_to_float32(m, f, opt);
                    if (f.cstep != plane) return false;
                    std::memcpy(dst, f.data, plane * 3 * sizeof(float));
                }
                stagingAllocator.flush(pr->staging[i].data);
            }
            if (job.timestep != pr->timestep) fillTimestep(pr->staging[2], plane, job.timestep);
            if (pr->cmd->submit_and_wait() != 0) return false;
            ncnn::Mat outFlow = pr->outFlow, outMask = pr->outMask;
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
            // While another program computes on the GPU too, RIFE's result now and then holds infinities or
            // NaNs over a whole rectangle (RX 9060 XT: up to a few per thousand pictures with a second RIFE
            // running; the same inputs alone, 400 times out of 400 right). The warp would read those places
            // from the picture's corner: a dark rectangle on that in-between. They become 0 here (no motion,
            // an even mix of A and B), and FrameGen shows the real picture when there are more than a few.
            const size_t badFlow = CopyFinite(flow, plane * 4, res.flow), badMask = CopyFinite(mask, plane, res.mask);
            res.invalid = badFlow + badMask;
            if (badFlow + badMask) {
                const uint64_t n = ++badResults_;
                if (n <= 3 || n % 100 == 0)
                    log::Warn("RIFE: {} valeur(s) invalide(s) (infini ou NaN) dans une image calculée {}x{} à t={:.2f} "
                              "(mouvement {}, masque {}), remplacée(s) par « pas de mouvement » ({} image(s) concernée(s) "
                              "depuis le démarrage)",
                        badFlow + badMask, job.width, job.height, job.timestep, badFlow, badMask, n);
            }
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
            if (ok) { // half that size too (FrameGen, very fast camera turns)
                Job half;
                half.width = (warm.width + 1) / 2;
                half.height = (warm.height + 1) / 2;
                half.a.assign(size_t(Padded(half.width)) * Padded(half.height) * 3, 0);
                half.b = half.a;
                halfOk_ = infer(half, r);
                if (!halfOk_) log::Warn("RIFE: la demi-taille ({}x{}) ne s'exécute pas", half.width, half.height);
            }
            if (!ok) {
                prepared.reset();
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

        // Job loop. The job and the result are swapped with the caller's, never freed: their few
        // megabytes are reused from one picture to the next.
        Job job;
        Result r;
        for (;;) {
            // Ahead of the next picture (same size as the last one, unless the job said otherwise).
            if (!prepared) {
                uint32_t w = job.nextWidth ? job.nextWidth : job.width, h = job.nextWidth ? job.nextHeight : job.height;
                if (!w) WorkSize(1920, 1080, w, h);
                prepare(static_cast<int>(Padded(w)), static_cast<int>(Padded(h)));
            }
            {
                std::unique_lock lock(mutex_);
                cv_.wait(lock, [&] { return jobCount_ > 0 || stop_.load(); });
                if (stop_) break;
                // The oldest waiting job; this thread's old one goes to the spare end of the list.
                std::swap(job, jobs_[0]);
                std::rotate(jobs_.begin(), jobs_.begin() + 1, jobs_.begin() + jobCount_);
                --jobCount_;
            }
            const auto s = std::chrono::steady_clock::now();
            if (!infer(job, r)) {
                log::Warn("RIFE: échec du calcul d'une image ({}x{})", job.width, job.height);
                continue;
            }
            r.ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - s).count();
            r.doneQpc = time::Now();
            const bool damaged = r.invalid > 0;
            averageMs_ = averageMs_.load() * 0.9f + r.ms * 0.1f;
            {
                std::lock_guard lock(mutex_);
                // A free place, else the oldest result (never taken: its picture was no longer needed).
                int slot = -1;
                for (int i = 0; i < kQueue && slot < 0; ++i)
                    if (!hasResult_[i]) slot = i;
                if (slot < 0) {
                    slot = 0;
                    for (int i = 1; i < kQueue; ++i)
                        if (results_[i].id < results_[slot].id) slot = i;
                }
                std::swap(results_[slot], r);
                hasResult_[slot] = true;
            }
            cv_.notify_all();
            if (damaged) {
                // The damage stays in RIFE's working memory: on a loaded GPU, the same area came out wrong
                // in the next 2 results too. That memory is given back, and the next result is made in new.
                prepared.reset();
                blobAllocator.clear();
            }
        }
        prepared.reset();
        net.clear();
        blobAllocator.clear();
        stagingAllocator.clear();
    }
    ncnn::destroy_gpu_instance();
}

} // namespace pv
