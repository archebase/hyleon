#pragma once

#include "hyleon/media/ffmpeg_guard.hpp"

namespace hyleon::media {

using duckdb::FileHandle;
using duckdb::OutOfMemoryException;

struct AvioBytes {
  const uint8_t* data = nullptr;
  size_t size = 0;
  size_t position = 0;
};

inline int ReadAvioBytes(void* opaque, uint8_t* buffer, int buffer_size) {
  return GuardAvCallback(AVERROR(EIO), [&] {
    auto* input = static_cast<AvioBytes*>(opaque);
    const size_t remaining = input->size - input->position;
    if (remaining == 0) {
      return AVERROR_EOF;
    }
    const auto copied =
        static_cast<int>(std::min<size_t>(remaining, static_cast<size_t>(buffer_size)));
    std::memcpy(buffer,
                std::span(input->data, input->size)
                    .subspan(input->position, static_cast<size_t>(copied))
                    .data(),
                static_cast<size_t>(copied));
    input->position += static_cast<size_t>(copied);
    return copied;
  });
}

template <class T>
inline int64_t ResolveAvioSeekTarget(const T& input, int64_t offset, int whence) {
  const auto size = static_cast<int64_t>(input.size);
  int64_t target = 0;
  switch (whence) {
    case SEEK_SET:
      target = offset;
      break;
    case SEEK_CUR:
      target = static_cast<int64_t>(input.position) + offset;
      break;
    case SEEK_END:
      target = size + offset;
      break;
    default:
      return AVERROR(EINVAL);
  }
  if (target < 0 || target > size) {
    return AVERROR(EINVAL);
  }
  return target;
}

inline int64_t SeekAvioBytes(void* opaque, int64_t offset, int whence) {
  return GuardAvCallback(AVERROR(EINVAL), [&] {
    auto* input = static_cast<AvioBytes*>(opaque);
    if (whence == AVSEEK_SIZE) {
      return static_cast<int64_t>(input->size);
    }
    const auto target = ResolveAvioSeekTarget(*input, offset, whence);
    if (target < 0) {
      return target;
    }
    input->position = static_cast<size_t>(target);
    return target;
  });
}

struct AvioFile {
  FileHandle* file = nullptr;
  idx_t size = 0;
  idx_t position = 0;
};

inline int ReadAvioFile(void* opaque, uint8_t* buffer, int buffer_size) {
  return GuardAvCallback(AVERROR(EIO), [&] {
    auto* input = static_cast<AvioFile*>(opaque);
    if (buffer_size <= 0) {
      return 0;
    }
    if (input->position >= input->size) {
      return AVERROR_EOF;
    }
    const auto remaining = input->size - input->position;
    const auto request = std::min<idx_t>(remaining, static_cast<idx_t>(buffer_size));
    const auto read = input->file->Read(buffer, request);
    if (read <= 0) {
      return AVERROR(EIO);
    }
    input->position += static_cast<idx_t>(read);
    return static_cast<int>(read);
  });
}

inline int64_t SeekAvioFile(void* opaque, int64_t offset, int whence) {
  return GuardAvCallback(AVERROR(EINVAL), [&] {
    auto* input = static_cast<AvioFile*>(opaque);
    if (whence == AVSEEK_SIZE) {
      return static_cast<int64_t>(input->size);
    }
    const auto target = ResolveAvioSeekTarget(*input, offset, whence);
    if (target < 0) {
      return target;
    }
    input->file->Seek(static_cast<idx_t>(target));
    input->position = static_cast<idx_t>(target);
    return target;
  });
}

struct AvioSource {
  void* opaque = nullptr;
  int (*read)(void*, uint8_t*, int) = nullptr;
  int64_t (*seek)(void*, int64_t, int) = nullptr;
};

inline AvIOContextPtr CreateAvIOContext(size_t buffer_size, int write_flag, void* opaque,
                                        int (*read)(void*, uint8_t*, int),
                                        int (*write)(void*, const uint8_t*, int),
                                        int64_t (*seek)(void*, int64_t, int)) {
  auto* buffer =
      static_cast<unsigned char*>(AllocOrThrow(av_malloc(buffer_size), "FFmpeg AVIO buffer"));
  AvIOContextPtr context(avio_alloc_context(buffer, static_cast<int>(buffer_size), write_flag,
                                            opaque, read, write, seek));
  if (context == nullptr) {
    av_free(buffer);
    throw OutOfMemoryException("failed to allocate FFmpeg AVIO context");
  }
  return context;
}

}
