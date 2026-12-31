#pragma once

#include <string>
#include <vector>

namespace duckdb {
class ClientContext;
class ExtensionLoader;
class FileSystem;
}

namespace hyleon::sql {

using duckdb::ClientContext;
using duckdb::ExtensionLoader;
using duckdb::FileSystem;

struct VideoProbeStream {
  int32_t stream_index = 0;
  std::string codec;
  int32_t width = 0;
  int32_t height = 0;
  std::string pixel_format;
  int64_t frame_count = 0;
  bool frame_count_unknown = false;
  double fps = 0;
  bool fps_unknown = false;
  double duration_s = 0;
  bool duration_s_unknown = false;
};

std::vector<VideoProbeStream> ProbeVideoStreams(ClientContext& context, FileSystem& file_system,
                                                const std::string& path);

void RegisterVideoProbe(ExtensionLoader& loader);

}
