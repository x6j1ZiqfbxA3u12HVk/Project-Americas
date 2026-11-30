p = r'C:\Users\Admin\Documents\GitHub\Project Americas\src\runtime\d3d12x\list.cpp'
b = open(p, 'rb').read()
crlf = b'\r\n' in b
s = b.decode('utf-8').replace('\r\n', '\n')


def rep(o, n):
    global s
    assert s.count(o) == 1, (o[:70], s.count(o))
    s = s.replace(o, n)


rep('''  uint64_t epoch = 0;  // the bindings' drop epoch when it began (bindings_drop_epoch)''',
    '''  uint64_t epoch = 0;  // the bindings' drop epoch when it began (bindings_drop_epoch)
  int stats_index = -1;  // AMERICAS_PIPELINE_STATS: its query in the world frame's statistics''')

# The statistics machinery, before host_begin.
rep('''ID3D12GraphicsCommandList* host_begin(CommandList* l) {''', '''// AMERICAS_PIPELINE_STATS=1 (diagnosis): each host list recorded while the world frame the
// summary describes is recorded counts its GPU work (pipeline statistics: mesh threads and the
// primitives they emit with mesh statistics, vertices, primitives clipped and kept, pixels
// shaded, compute threads), logged once that frame is presented: which stage loses a frame's
// geometry.
struct PipelineStats {
  ComPtr<ID3D12QueryHeap> heap;
  ComPtr<ID3D12Resource> back;
  D3D12_QUERY_TYPE type = D3D12_QUERY_TYPE_PIPELINE_STATISTICS;
  bool mesh = false;
  std::mutex lock;
  uint32_t next = 0;
  std::vector<std::string> names;
  static constexpr uint32_t kQueries = 1024;
};

bool world_frame_recording();

PipelineStats* pipeline_stats() {
  static PipelineStats* const made = []() -> PipelineStats* {
    if (!GetEnvironmentVariableA("AMERICAS_PIPELINE_STATS", nullptr, 0)) return nullptr;
    present::HostGpu* gpu = present::host_gpu();
    if (!gpu) return nullptr;
    auto* p = new PipelineStats;
    D3D12_FEATURE_DATA_D3D12_OPTIONS9 o9{};
    p->mesh = SUCCEEDED(gpu->device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS9, &o9, sizeof o9)) && o9.MeshShaderPipelineStatsSupported;
    p->type = p->mesh ? D3D12_QUERY_TYPE_PIPELINE_STATISTICS1 : D3D12_QUERY_TYPE_PIPELINE_STATISTICS;
    D3D12_QUERY_HEAP_DESC q{};
    q.Type = p->mesh ? D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1 : D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS;
    q.Count = PipelineStats::kQueries;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC b{};
    b.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    b.Width = uint64_t{PipelineStats::kQueries} * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1);
    b.Height = b.DepthOrArraySize = b.MipLevels = 1;
    b.SampleDesc.Count = 1;
    b.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(gpu->device->CreateQueryHeap(&q, IID_PPV_ARGS(&p->heap))) ||
        FAILED(gpu->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&p->back)))) {
      logf("gpu: no pipeline statistics");
      return nullptr;
    }
    p->names.resize(PipelineStats::kQueries);
    logf("gpu: pipeline statistics on (%s)", p->mesh ? "with mesh statistics" : "without mesh statistics");
    return p;
  }();
  return made;
}

void stats_begin(HostList& h, const std::string& name) {
  h.stats_index = -1;
  PipelineStats* p = pipeline_stats();
  if (!p || !world_frame_recording()) return;
  std::lock_guard g(p->lock);
  if (p->next >= PipelineStats::kQueries) return;
  h.stats_index = static_cast<int>(p->next++);
  p->names[h.stats_index] = name;
  h.list->BeginQuery(p->heap.Get(), p->type, static_cast<UINT>(h.stats_index));
}

void stats_end(HostList& h) {
  PipelineStats* p = pipeline_stats();
  if (!p || h.stats_index < 0) return;
  const UINT i = static_cast<UINT>(h.stats_index);
  const UINT64 size = p->mesh ? sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1) : sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
  h.list->EndQuery(p->heap.Get(), p->type, i);
  h.list->ResolveQueryData(p->heap.Get(), p->type, i, 1, p->back.Get(), i * size);
  h.stats_index = -1;
}

}  // namespace

// Once the world frame is presented (list.cpp's summary): the GPU waited for, the statistics read.
void report_pipeline_stats() {
  PipelineStats* p = pipeline_stats();
  if (!p) return;
  uint32_t n;
  {
    std::lock_guard g(p->lock);
    n = p->next;
  }
  if (!n) return;
  present::HostGpu* gpu = present::host_gpu();
  gpu->wait_idle();
  const uint8_t* data = nullptr;
  if (FAILED(p->back->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint8_t**>(&data))))) return;
  const UINT64 size = p->mesh ? sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1) : sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
  D3D12_QUERY_DATA_PIPELINE_STATISTICS1 total{};
  for (uint32_t i = 0; i < n; ++i) {
    D3D12_QUERY_DATA_PIPELINE_STATISTICS1 q{};
    std::memcpy(&q, data + i * size, static_cast<size_t>(size));
    total.IAVertices += q.IAVertices, total.VSInvocations += q.VSInvocations, total.CInvocations += q.CInvocations;
    total.CPrimitives += q.CPrimitives, total.PSInvocations += q.PSInvocations, total.CSInvocations += q.CSInvocations;
    total.MSInvocations += q.MSInvocations, total.MSPrimitives += q.MSPrimitives;
    if (!q.MSInvocations && !q.VSInvocations && !q.CInvocations && !q.PSInvocations && !q.CSInvocations) continue;
    logf("stats: list %u (%s): mesh threads %llu prims %llu, vertices %llu, clipper in %llu out %llu, pixels %llu, compute threads %llu", i,
         p->names[i].c_str(), static_cast<unsigned long long>(q.MSInvocations), static_cast<unsigned long long>(q.MSPrimitives),
         static_cast<unsigned long long>(q.VSInvocations), static_cast<unsigned long long>(q.CInvocations),
         static_cast<unsigned long long>(q.CPrimitives), static_cast<unsigned long long>(q.PSInvocations),
         static_cast<unsigned long long>(q.CSInvocations));
  }
  logf("stats: the world frame's %u lists: mesh threads %llu prims %llu, vertices %llu, clipper in %llu out %llu, pixels %llu, compute threads %llu", n,
       static_cast<unsigned long long>(total.MSInvocations), static_cast<unsigned long long>(total.MSPrimitives),
       static_cast<unsigned long long>(total.VSInvocations), static_cast<unsigned long long>(total.CInvocations),
       static_cast<unsigned long long>(total.CPrimitives), static_cast<unsigned long long>(total.PSInvocations),
       static_cast<unsigned long long>(total.CSInvocations));
  p->back->Unmap(0, nullptr);
}

namespace {

ID3D12GraphicsCommandList* host_begin(CommandList* l) {''')

rep('''  h.has_viewport = h.has_scissor = h.has_topology = false;
  return h.list.Get();
}''', '''  h.has_viewport = h.has_scissor = h.has_topology = false;
  {
    char name[32];
    std::snprintf(name, sizeof name, "%p", static_cast<void*>(l));
    stats_begin(h, name);
  }
  return h.list.Get();
}''')
rep('''  if (!back.empty()) h.list->ResourceBarrier(static_cast<UINT>(back.size()), back.data());
  h.states.clear();
  const HRESULT hr = h.list->Close();''', '''  if (!back.empty()) h.list->ResourceBarrier(static_cast<UINT>(back.size()), back.data());
  h.states.clear();
  stats_end(h);
  const HRESULT hr = h.list->Close();''')
# world_frame_recording: after g_world_summary is defined.
rep('''bool summarized(uint64_t frame) { return frame <= 3 || frame % 300 == 0 || traced_summary(frame); }''',
    '''bool summarized(uint64_t frame) { return frame <= 3 || frame % 300 == 0 || traced_summary(frame); }''')
rep('''    if (traced_summary(f.frame)) dump_frame_targets();  // AMERICAS_DUMP_TARGETS''',
    '''    if (traced_summary(f.frame)) {
      report_pipeline_stats();  // AMERICAS_PIPELINE_STATS
      dump_frame_targets();     // AMERICAS_DUMP_TARGETS
    }''')
if crlf:
    s = s.replace('\n', '\r\n')
open(p, 'wb').write(s.encode('utf-8'))
print('ok')
