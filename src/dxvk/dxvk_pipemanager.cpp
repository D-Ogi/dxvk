// Changes for Nagi (amdgpu-wddm): Copyright (c) 2026 D-Ogi. PolyForm Noncommercial License 1.0.0, see NOTICE.

#include <optional>

#include "dxvk_device.h"
#include "dxvk_pipemanager.h"
#include "dxvk_shader_ir.h"

namespace dxvk {

  namespace {

    // Set while a worker of inline execution compiles, see compileHasFallback
    thread_local bool t_compileHasFallback = false;

    struct DxvkFallbackScope {
      DxvkFallbackScope()  { t_compileHasFallback = true; }
      ~DxvkFallbackScope() { t_compileHasFallback = false; }
    };

  }


  DxvkPipelineWorkers::DxvkPipelineWorkers(
          DxvkDevice*                     device)
  : m_device(device) {

  }


  DxvkPipelineWorkers::~DxvkPipelineWorkers() {
    this->stopWorkers();
  }


  DxvkDeferredCompileStats DxvkPipelineWorkers::getDeferredStats() {
    std::unique_lock lock(m_lock);

    DxvkDeferredCompileStats result = { };
    result.translationsQueued = m_translationsQueued;
    result.librariesQueued    = m_librariesQueued;
    result.librariesCompiled  = m_librariesCompiled;
    result.compileErrors      = m_compileErrors.load();
    result.optimizedQueued    = m_optimizedQueued;
    result.optimizedCompiled  = m_optimizedCompiled;
    result.optimizedMicros    = m_optimizedMicros;
    result.optimizedMaxMicros = m_optimizedMaxMicros;
    result.optimizedHeld      = m_optimizedHeld;
    result.librariesOnWorkers = m_librariesOnWorkers.load();
    result.optimizedOnWorkers = m_optimizedOnWorkers.load();
    result.workerFailures     = m_workerFailures.load();

    for (const auto& bucket : m_buckets)
      result.translationsPending += bucket.queue.size();

    for (const auto& queue : m_readyLibraries)
      result.librariesReady += queue.size();

    return result;
  }


  bool DxvkPipelineWorkers::translatesOnWorkers() const {
    return m_device->isInlineExecution()
        && m_device->config().translateShadersOnWorkers;
  }


  bool DxvkPipelineWorkers::compilesOnWorkers() const {
    return translatesOnWorkers()
        && m_device->config().compilePipelinesOnWorkers;
  }


  bool DxvkPipelineWorkers::compileHasFallback() {
    return t_compileHasFallback;
  }


  void DxvkPipelineWorkers::compilePipelineLibrary(
          DxvkShaderPipelineLibrary*      library,
          DxvkPipelinePriority            priority) {
    if (m_device->isInlineExecution()) {
      if (compilesOnWorkers()) {
        // The worker also translates if no one did yet
        std::unique_lock lock(m_lock);
        this->startWorkers();

        m_tasksTotal += 1;

        PipelineEntry entry(library);
        entry.priority = priority;

        m_buckets[uint32_t(priority)].queue.push(entry);
        notifyWorkers(priority);
        return;
      }

      if (translatesOnWorkers()) {
        std::unique_lock lock(m_lock);
        queueReadyLibraryLocked(library, priority);
        return;
      }

      m_tasksTotal += 1;
      library->compilePipeline();
      m_tasksCompleted += 1;
      return;
    }

    std::unique_lock lock(m_lock);
    this->startWorkers();

    m_tasksTotal += 1;

    m_buckets[uint32_t(priority)].queue.emplace(library);
    notifyWorkers(priority);
  }


  void DxvkPipelineWorkers::compileShader(
    const Rc<DxvkShader>&                 shader,
          DxvkShaderPipelineLibrary*      library,
          DxvkPipelinePriority            priority) {
    std::unique_lock lock(m_lock);
    this->startWorkers();

    m_tasksTotal += 1;
    m_translationsQueued += 1u;

    m_buckets[uint32_t(priority)].queue.emplace(shader, library, priority);
    notifyWorkers(priority);
  }


  void DxvkPipelineWorkers::queueReadyLibraryLocked(
          DxvkShaderPipelineLibrary*      library,
          DxvkPipelinePriority            priority) {
    // Low priority does not occur for libraries; it shares the normal queue
    uint32_t index = priority == DxvkPipelinePriority::High ? 0u : 1u;

    m_tasksTotal += 1;
    m_librariesQueued += 1u;

    m_readyLibraries[index].push(library);
  }


  void DxvkPipelineWorkers::compileGraphicsPipeline(
          DxvkGraphicsPipeline*           pipeline,
    const DxvkGraphicsPipelineStateInfo&  state,
          DxvkPipelinePriority            priority) {
    if (m_device->isInlineExecution()) {
      // The thread that draws would compile the optimized variant right after fast-linking the
      // base pipeline and pay for both. A worker compiles it, or without compiles on workers,
      // compileDeferred; the base pipeline serves until then. Without a budget, only base
      // pipelines are used.
      if (m_device->config().inlinePipelineBudget <= 0)
        return;

      if (!compilesOnWorkers()) {
        std::unique_lock lock(m_lock);
        pipeline->acquirePipeline();
        m_tasksTotal += 1;
        m_optimizedQueued += 1u;

        m_deferred.emplace(pipeline, state);
        return;
      }
    }

    std::unique_lock lock(m_lock);
    this->startWorkers();

    pipeline->acquirePipeline();
    m_tasksTotal += 1;

    m_buckets[uint32_t(priority)].queue.emplace(pipeline, state);
    notifyWorkers(priority);
  }


  size_t DxvkPipelineWorkers::compileDeferred(
          std::chrono::microseconds       budget,
          DxvkDeferredScope               scope) {
    auto t0 = dxvk::high_resolution_clock::now();

    auto budgetLeft = [t0, budget] {
      return dxvk::high_resolution_clock::now() - t0 < budget;
    };

    std::unique_lock lock(m_lock);

    // Libraries first: a draw that finds its library missing compiles it on
    // the spot, while a missing optimized pipeline only costs GPU time.
    for (auto& queue : m_readyLibraries) {
      // Each entry is looked at once, so a library that went back is not retried
      size_t count = queue.size();

      while (count-- && budgetLeft()) {
        DxvkShaderPipelineLibrary* library = queue.front();
        queue.pop();

        // Queued libraries are translated; never translate on this thread
        if (!library->isReadyToCompile()) {
          queue.push(library);
          continue;
        }

        lock.unlock();

        try {
          library->compilePipeline();
        } catch (const DxvkError& e) {
          m_compileErrors += 1u;
          Logger::err(str::format("DxvkPipelineWorkers: Deferred library: ", e.message()));
        } catch (const std::exception& e) {
          m_compileErrors += 1u;
          Logger::err(str::format("DxvkPipelineWorkers: Deferred library: ", e.what()));
        }

        m_tasksCompleted += 1;

        lock.lock();
        m_librariesCompiled += 1u;
      }
    }

    size_t pending = m_readyLibraries[0].size() + m_readyLibraries[1].size();

    if (scope == DxvkDeferredScope::Libraries)
      return pending;

    if (m_deferred.empty())
      return pending;

    // The budget only decides whether a compile starts. One optimized compile of a large shader takes
    // 50-900 ms on the BC-250, so a slice at every present made every frame that long while a backlog
    // lasted (BD-216). Space the slices so that they take at most the configured share of wall time;
    // the fast-linked pipelines serve until then.
    auto t1 = dxvk::high_resolution_clock::now();

    if (t1 < m_optimizedNotBefore) {
      m_optimizedHeld += 1u;
      return pending + m_deferred.size();
    }

    uint64_t compiled = 0u;

    while (!m_deferred.empty()) {
      if (!budgetLeft())
        break;

      PipelineEntry entry = m_deferred.front();
      m_deferred.pop();

      lock.unlock();

      entry.graphicsPipeline->compilePipeline(entry.graphicsState);
      entry.graphicsPipeline->releasePipeline();
      m_tasksCompleted += 1;

      lock.lock();
      compiled += 1u;
    }

    if (compiled) {
      auto t2 = dxvk::high_resolution_clock::now();
      auto slice = std::chrono::duration_cast<std::chrono::microseconds>(t2 - t1);

      int64_t share = std::clamp(m_device->config().inlineOptimizedShare, 1, 100);
      m_optimizedNotBefore = t2 + slice * (100 - share) / share;

      m_optimizedCompiled += compiled;
      m_optimizedMicros += uint64_t(slice.count());
      m_optimizedMaxMicros = std::max(m_optimizedMaxMicros, uint64_t(slice.count()));
    }

    return pending + m_deferred.size();
  }


  void DxvkPipelineWorkers::stopWorkers() {
    { std::unique_lock lock(m_lock);

      // Deferred pipelines may already be gone when this runs
      // from the destructor, so drop their entries untouched.
      m_deferred = { };

      for (auto& queue : m_readyLibraries)
        queue = { };

      if (!m_workersRunning)
        return;

      m_workersRunning = false;

      for (uint32_t i = 0; i < m_buckets.size(); i++)
        m_buckets[i].cond.notify_all();
    }

    // A worker that fails a compile after this point does not queue it again
    for (auto& worker : m_workers)
      worker.join();

    m_workers.clear();

    // Drop queued translations, and the shader references they hold
    std::unique_lock lock(m_lock);

    for (auto& bucket : m_buckets)
      bucket.queue = { };
  }


  void DxvkPipelineWorkers::notifyWorkers(DxvkPipelinePriority priority) {
    uint32_t index = uint32_t(priority);

    // If any workers are idle in a suitable set, notify the corresponding
    // condition variable. If all workers are busy anyway, we know that the
    // job is going to be picked up at some point anyway.
    for (uint32_t i = index; i < m_buckets.size(); i++) {
      if (m_buckets[i].idleWorkers) {
        m_buckets[i].cond.notify_one();
        break;
      }
    }
  }


  void DxvkPipelineWorkers::compileLibraryOnWorker(
          DxvkShaderPipelineLibrary*      library,
          DxvkPipelinePriority            priority) {
    // The calling thread repeats a compile that fails here and reports
    // its own failure, so a failure here is not an error (BD-216). On
    // the BC-250, the driver refuses work that needs a new allocation
    // on a thread outside a DDI call, see d3d11-ddi-engine.md E2.
    DxvkCompileResult result = DxvkCompileResult::Repeat;

    try {
      DxvkFallbackScope scope;
      result = library->compilePipeline();
    } catch (const DxvkError&) {
    } catch (const std::exception&) {
    }

    if (result != DxvkCompileResult::Repeat) {
      if (result == DxvkCompileResult::Compiled)
        m_librariesOnWorkers += 1u;
      return;
    }

    m_workerFailures += 1u;

    std::unique_lock lock(m_lock);

    if (m_workersRunning)
      queueReadyLibraryLocked(library, priority);
  }


  void DxvkPipelineWorkers::compileOptimizedOnWorker(
    const PipelineEntry&                  entry) {
    DxvkCompileResult result;

    { DxvkFallbackScope scope;
      result = entry.graphicsPipeline->compilePipeline(entry.graphicsState);
    }

    if (result != DxvkCompileResult::Repeat) {
      if (result == DxvkCompileResult::Compiled)
        m_optimizedOnWorkers += 1u;

      entry.graphicsPipeline->releasePipeline();
      return;
    }

    m_workerFailures += 1u;

    std::unique_lock lock(m_lock);

    if (!m_workersRunning) {
      lock.unlock();
      entry.graphicsPipeline->releasePipeline();
      return;
    }

    // The entry keeps the reference that compileGraphicsPipeline took;
    // compileDeferred releases it after its compile, which inlineOptimizedShare paces
    m_tasksTotal += 1;
    m_optimizedQueued += 1u;

    m_deferred.push(entry);
  }


  void DxvkPipelineWorkers::startWorkers() {
    if (!std::exchange(m_workersRunning, true)) {
      // Determine number of available CPU cores, and clamp to a useful
      // range. DXVK is not tested on extremely high core counts, and
      // parallelism may be limited past a certain point.
      uint32_t coreCount = dxvk::thread::hardware_concurrency();
      coreCount = std::clamp(coreCount, 1u, 64u);

      if (m_device->config().numCompilerThreads > 0)
        coreCount = m_device->config().numCompilerThreads;

      // Reduce worker count on 32-bit to save adderss space
      uint32_t workerCount = coreCount;

      if (env::is32BitHostPlatform())
        workerCount = std::min(workerCount, 8u);

      // Number of workers that can process pipeline pipelines with normal
      // priority. Any other workers can only build high-priority pipelines.
      // Base this on the available core count, not the worker count, since
      // that is what determines the impact of having multiple threads do
      // heavy CPU work.
      uint32_t npWorkerCount = std::clamp(((coreCount - 1) * 5) / 7, 1u, workerCount);
      uint32_t lpWorkerCount = std::clamp(((coreCount - 1) * 2) / 7, 1u, workerCount);

      m_workers.reserve(workerCount);

      for (size_t i = 0; i < workerCount; i++) {
        DxvkPipelinePriority priority = DxvkPipelinePriority::Normal;

        if (i >= npWorkerCount)
          priority = DxvkPipelinePriority::High;
        else if (i < lpWorkerCount)
          priority = DxvkPipelinePriority::Low;

        auto& worker = m_workers.emplace_back([this, priority] {
          runWorker(priority);
        });
        
        worker.set_priority(ThreadPriority::Lowest);
      }

      Logger::info(str::format("DXVK: Using ", workerCount, " compiler threads"));
    }
  }


  void DxvkPipelineWorkers::runWorker(DxvkPipelinePriority maxPriority) {
    static const std::array<char, 3> suffixes = { 'h', 'n', 'l' };

    const uint32_t maxPriorityIndex = uint32_t(maxPriority);
    env::setThreadName(str::format("dxvk-shader-", suffixes.at(maxPriorityIndex)));

    // A log sink may only be called inside an engine call, see Logger
    Logger::deferThreadLines();
    DxvkIrShader::setWorkerThread();

    // BD-327: inside the host's worker scope, hosted RADV can get the driver-internal memory of the
    // pipelines this thread creates (a new shader arena). Left on every way out of this function.
    struct WorkerScope {
      const DxvkDevice* device;
      explicit WorkerScope(const DxvkDevice* d) : device(d) { device->setWorkerScope(true); }
      ~WorkerScope() { device->setWorkerScope(false); }
    } workerScope(m_device);

    while (true) {
      PipelineEntry entry;

      { std::unique_lock lock(m_lock);
        auto& bucket = m_buckets[maxPriorityIndex];

        bucket.idleWorkers += 1;
        bucket.cond.wait(lock, [this, maxPriorityIndex, &entry] {
          // Attempt to fetch a work item from the
          // highest-priority queue that is not empty
          for (uint32_t i = 0; i <= maxPriorityIndex; i++) {
            if (!m_buckets[i].queue.empty()) {
              entry = m_buckets[i].queue.front();
              m_buckets[i].queue.pop();
              return true;
            }
          }

          return !m_workersRunning;
        });

        bucket.idleWorkers -= 1;

        // Skip pending work, exiting early is
        // more important in this case.
        if (!m_workersRunning)
          break;
      }

      if (entry.shader) {
        // Translation only (inline execution): no Vulkan call on this thread
        bool translated = false;

        try {
          entry.shader->compile();
          translated = true;
        } catch (const DxvkError& e) {
          m_compileErrors += 1u;
          Logger::err(str::format("DxvkPipelineWorkers: Translation: ", e.message()));
        } catch (const std::exception& e) {
          m_compileErrors += 1u;
          Logger::err(str::format("DxvkPipelineWorkers: Translation: ", e.what()));
        }

        // A failed translation is left to the first draw that needs it,
        // which fails the same way and reports it on the device
        if (translated && compilesOnWorkers()) {
          compileLibraryOnWorker(entry.pipelineLibrary, entry.priority);
        } else {
          std::unique_lock lock(m_lock);

          if (translated && m_workersRunning)
            queueReadyLibraryLocked(entry.pipelineLibrary, entry.priority);
        }
      } else if (entry.pipelineLibrary) {
        if (m_device->isInlineExecution())
          compileLibraryOnWorker(entry.pipelineLibrary, entry.priority);
        else
          entry.pipelineLibrary->compilePipeline();
      } else if (entry.graphicsPipeline) {
        if (m_device->isInlineExecution()) {
          compileOptimizedOnWorker(entry);
        } else {
          entry.graphicsPipeline->compilePipeline(entry.graphicsState);
          entry.graphicsPipeline->releasePipeline();
        }
      }

      m_tasksCompleted += 1;
    }
  }


  DxvkPipelineManager::DxvkPipelineManager(
          DxvkDevice*         device)
  : m_device    (device),
    m_workers   (device) {
    Logger::info(str::format("Graphics pipeline libraries ",
      (m_device->canUseGraphicsPipelineLibrary() ? "supported" : "not supported")));

    if (!m_device->canUseDescriptorHeap())
      m_specLayout = createSpecDataSetLayout();
  }
  
  
  DxvkPipelineManager::~DxvkPipelineManager() {
    auto vk = m_device->vkd();

    if (!m_device->canUseDescriptorHeap())
      vk->vkDestroyDescriptorSetLayout(vk->device(), m_specLayout, nullptr);
  }
  
  
  DxvkComputePipeline* DxvkPipelineManager::createComputePipeline(
    const DxvkComputePipelineShaders& shaders) {
    if (shaders.cs == nullptr)
      return nullptr;
    
    std::lock_guard<dxvk::mutex> lock(m_pipelineMutex);
    
    auto pair = m_computePipelines.find(shaders);
    if (pair != m_computePipelines.end())
      return &pair->second;

    DxvkShaderPipelineLibraryKey key;
    key.addShader(shaders.cs);

    auto library = findPipelineLibraryLocked(key);

    auto iter = m_computePipelines.emplace(
      std::piecewise_construct,
      std::tuple(shaders),
      std::tuple(m_device, this, shaders, library));
    return &iter.first->second;
  }
  
  
  DxvkGraphicsPipeline* DxvkPipelineManager::createGraphicsPipeline(
    const DxvkGraphicsPipelineShaders& shaders) {
    if (shaders.vs == nullptr)
      return nullptr;
    
    std::lock_guard<dxvk::mutex> lock(m_pipelineMutex);

    auto pair = m_graphicsPipelines.find(shaders);
    if (pair != m_graphicsPipelines.end())
      return &pair->second;

    DxvkShaderPipelineLibraryKey vsKey;
    vsKey.addShader(shaders.vs);

    if (shaders.tcs) vsKey.addShader(shaders.tcs);
    if (shaders.tes) vsKey.addShader(shaders.tes);
    if (shaders.gs) vsKey.addShader(shaders.gs);

    DxvkShaderPipelineLibrary* vsLibrary = findPipelineLibraryLocked(vsKey);

    if (!vsLibrary) {
      // If multiple shader stages are participating, create a
      // pipeline library so that it can potentially be reused.
      // Don't dispatch the pipeline library to a worker thread
      // since it should be compiled on demand anyway.
      vsLibrary = createPipelineLibraryLocked(vsKey);
    }

    DxvkShaderPipelineLibraryKey fsKey;

    if (shaders.fs)
      fsKey.addShader(shaders.fs);

    DxvkShaderPipelineLibrary* fsLibrary = findPipelineLibraryLocked(fsKey);

    auto iter = m_graphicsPipelines.emplace(
      std::piecewise_construct,
      std::tuple(shaders),
      std::tuple(m_device, this, shaders, vsLibrary, fsLibrary));
    return &iter.first->second;
  }

  
  DxvkShaderPipelineLibrary* DxvkPipelineManager::createShaderPipelineLibrary(
    const DxvkShaderPipelineLibraryKey& key) {
    std::lock_guard<dxvk::mutex> lock(m_pipelineMutex);
    return createPipelineLibraryLocked(key);
  }


  DxvkGraphicsPipelineVertexInputLibrary* DxvkPipelineManager::createVertexInputLibrary(
    const DxvkGraphicsPipelineVertexInputState& state) {
    std::lock_guard<dxvk::mutex> lock(m_pipelineMutex);

    auto pair = m_vertexInputLibraries.find(state);
    if (pair != m_vertexInputLibraries.end())
      return &pair->second;

    auto iter = m_vertexInputLibraries.emplace(
      std::piecewise_construct,
      std::tuple(state),
      std::tuple(m_device, state));
    return &iter.first->second;
  }


  DxvkGraphicsPipelineFragmentOutputLibrary* DxvkPipelineManager::createFragmentOutputLibrary(
    const DxvkGraphicsPipelineFragmentOutputState& state) {
    std::lock_guard<dxvk::mutex> lock(m_pipelineMutex);

    auto pair = m_fragmentOutputLibraries.find(state);
    if (pair != m_fragmentOutputLibraries.end())
      return &pair->second;

    auto iter = m_fragmentOutputLibraries.emplace(
      std::piecewise_construct,
      std::tuple(state),
      std::tuple(m_device, state));
    return &iter.first->second;
  }
  
  
  void DxvkPipelineManager::registerShader(
    const Rc<DxvkShader>&         shader) {
    DxvkShaderPipelineLibraryKey key;
    key.addShader(shader);

    auto library = createShaderPipelineLibrary(key);

    // With inline execution, the library's Vulkan part must stay on this
    // thread, but the translation before it need not: a worker translates,
    // and the library waits for compileDeferred or the first draw.
    if (m_workers.translatesOnWorkers() && !shader->isCompileDone())
      m_workers.compileShader(shader, library, DxvkPipelinePriority::Normal);
    else
      m_workers.compilePipelineLibrary(library, DxvkPipelinePriority::Normal);
  }


  void DxvkPipelineManager::requestCompileShader(
    const Rc<DxvkShader>&         shader) {
    // Notify immediately so that this only gets called
    // once, even if compilation does ot start immediately
    if (!shader->notifyCompile())
      return;

    // Dispatch high-priority compile job
    DxvkShaderPipelineLibraryKey key;
    key.addShader(shader);

    auto library = findPipelineLibrary(key);

    if (!library)
      return;

    if (m_workers.translatesOnWorkers() && !shader->isCompileDone())
      m_workers.compileShader(shader, library, DxvkPipelinePriority::High);
    else
      m_workers.compilePipelineLibrary(library, DxvkPipelinePriority::High);
  }


  DxvkPipelineCount DxvkPipelineManager::getPipelineCount() const {
    DxvkPipelineCount result;
    result.numGraphicsPipelines = m_stats.numGraphicsPipelines.load();
    result.numGraphicsLibraries = m_stats.numGraphicsLibraries.load();
    result.numComputePipelines  = m_stats.numComputePipelines.load();
    return result;
  }


  void DxvkPipelineManager::stopWorkerThreads() {
    m_workers.stopWorkers();
  }


  const DxvkDescriptorSetLayout* DxvkPipelineManager::createDescriptorSetLayout(
    const DxvkDescriptorSetLayoutKey& key) {
    std::lock_guard<dxvk::mutex> lock(m_layoutMutex);

    auto pair = m_descriptorSetLayouts.find(key);
    if (pair != m_descriptorSetLayouts.end())
      return &pair->second;

    auto iter = m_descriptorSetLayouts.emplace(
      std::piecewise_construct,
      std::tuple(key),
      std::tuple(m_device, key));
    return &iter.first->second;
  }


  const DxvkPipelineLayout* DxvkPipelineManager::createPipelineLayout(
    const DxvkPipelineLayoutKey& key) {
    std::lock_guard<dxvk::mutex> lock(m_layoutMutex);

    auto pair = m_pipelineLayouts.find(key);
    if (pair != m_pipelineLayouts.end())
      return &pair->second;

    auto iter = m_pipelineLayouts.emplace(
      std::piecewise_construct,
      std::tuple(key),
      std::tuple(m_device, key));
    return &iter.first->second;
  }


  DxvkShaderPipelineLibrary* DxvkPipelineManager::createPipelineLibraryLocked(
    const DxvkShaderPipelineLibraryKey& key) {
    auto iter = m_shaderLibraries.emplace(
      std::piecewise_construct,
      std::tuple(key),
      std::tuple(m_device, this, key));
    return &iter.first->second;
  }


  DxvkShaderPipelineLibrary* DxvkPipelineManager::findPipelineLibrary(
    const DxvkShaderPipelineLibraryKey& key) {
    std::lock_guard<dxvk::mutex> lock(m_pipelineMutex);
    return findPipelineLibraryLocked(key);
  }


  DxvkShaderPipelineLibrary* DxvkPipelineManager::findPipelineLibraryLocked(
    const DxvkShaderPipelineLibraryKey& key) {
    auto pair = m_shaderLibraries.find(key);

    if (pair != m_shaderLibraries.end())
      return &pair->second;

    return createPipelineLibraryLocked(key);
  }


  VkDescriptorSetLayout DxvkPipelineManager::createSpecDataSetLayout() {
    auto vk = m_device->vkd();

    VkDescriptorSetLayoutBinding binding = {};
    binding.stageFlags = VK_SHADER_STAGE_ALL_GRAPHICS;

    if (m_device->canUseDescriptorBuffer()) {
      binding.descriptorType = VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK;
      binding.descriptorCount = sizeof(DxvkScInfo);
    } else {
      binding.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
      binding.descriptorCount = 1u;
    }

    VkDescriptorSetLayoutCreateInfo info = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    info.bindingCount = 1u;
    info.pBindings = &binding;

    if (m_device->canUseDescriptorBuffer())
      info.flags |= VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT;

    VkDescriptorSetLayout layout = VK_NULL_HANDLE;
    VkResult vr = vk->vkCreateDescriptorSetLayout(vk->device(), &info, nullptr, &layout);

    if (vr != VK_SUCCESS)
      throw DxvkError("DXVK: Failed to create spec data fallback layout");

    return layout;
  }

}
