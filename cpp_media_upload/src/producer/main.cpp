#include "common/util.hpp"
#include "media.grpc.pb.h"
#include <grpcpp/grpcpp.h>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <syncstream>
#include <thread>
#include <vector>
namespace fs = std::filesystem;
namespace proto = mediaupload::v1;
namespace {
struct ProducerConfig {
  std::string server = "127.0.0.1:50051";
  fs::path source_root = "./samples";
  std::size_t p = 2;
  std::size_t chunk_bytes = 64 * 1024;
  int deadline_seconds = 1800;
  int retries = 0;
};
void usage() {
  std::cout << "Usage: media_producer [options]\n"
    "  --p N                Producer thread count (default 2)\n"
    "  --source-root PATH   Folders producer_1 ... producer_p (default ./samples)\n"
    "  --server HOST:PORT   Consumer gRPC endpoint (default 127.0.0.1:50051)\n"
    "  --chunk-kb N         Upload chunk KiB, 1..256 (default 64)\n"
    "  --deadline-sec N     Deadline per upload (default 1800)\n"
    "  --retries N          Transport retries per file, 0..10 (default 0)\n";
}
ProducerConfig options(int argc, char** argv) {
  ProducerConfig config;
  for (int i = 1; i < argc; ++i) {
    const std::string flag(argv[i]);
    if (flag == "--help") { usage(); std::exit(0); }
    if (i+1 >= argc) throw std::invalid_argument("Missing value for " + flag);
    const std::string val(argv[++i]);
    if (flag == "--p") config.p = std::stoul(val);
    else if (flag == "--source-root") config.source_root = val;
    else if (flag == "--server") config.server = val;
    else if (flag == "--chunk-kb") config.chunk_bytes = std::stoul(val) * 1024;
    else if (flag == "--deadline-sec") config.deadline_seconds = std::stoi(val);
    else if (flag == "--retries") {
      std::size_t used = 0;
      config.retries = std::stoi(val, &used);
      if (used != val.size() || config.retries < 0 || config.retries > 10)
        throw std::invalid_argument("--retries out of range (0..10)");
    }
    else throw std::invalid_argument("Unknown option " + flag);
  }
  if (config.p < 1 || config.p > 64 || config.chunk_bytes < 1024 || config.chunk_bytes > 256*1024 || config.deadline_seconds < 1)
    throw std::invalid_argument("Invalid p, chunk size or deadline");
  return config;
}
void log(const std::string& worker, const std::string& message) {
  std::osyncstream(std::cout) << media::utc_now() << " [" << worker << "] " << message << std::endl;
}
bool video_extension(const fs::path& file) {
  std::string ext = file.extension().string();
  std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
  return ext == ".mp4" || ext == ".mkv" || ext == ".mov" || ext == ".webm";
}
grpc::Status upload_attempt(const ProducerConfig& cfg, proto::MediaUploadService::Stub& client,
                            const proto::UploadMetadata& metadata, std::istream& input,
                            proto::UploadReply& result) {
  const auto& name = metadata.original_filename();
  const auto& producer_id = metadata.producer_id();
  const auto offset = metadata.resume_offset();
  const auto bytes = metadata.total_size_bytes();
  if (offset > 0)
    log(producer_id, "resuming file=" + name + " from_byte=" + std::to_string(offset) +
      " of " + std::to_string(bytes));
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(cfg.deadline_seconds));
  auto stream = client.UploadVideo(&context, &result);
  proto::UploadRequest header;
  *header.mutable_metadata() = metadata;
  bool wrote = stream->Write(header);
  std::vector<char> buffer(cfg.chunk_bytes);
  std::uint64_t sent = 0;
  while (wrote && offset + sent < bytes) {
    const auto remaining = bytes - offset - sent;
    input.read(buffer.data(), static_cast<std::streamsize>(std::min<std::uint64_t>(buffer.size(), remaining)));
    const auto count = input.gcount();
    if (!input) { context.TryCancel(); break; }
    proto::UploadRequest packet;
    packet.set_chunk(buffer.data(), static_cast<std::size_t>(count));
    wrote = stream->Write(packet);
    if (wrote) sent += static_cast<std::uint64_t>(count);
  }
  stream->WritesDone();
  const auto grpc_status = stream->Finish();
  const std::string attempt = "file=" + name + " bytes_sent=" + std::to_string(sent);
  const std::string resumed = offset > 0 ? " resumed=true" : " resumed=false";
  if (!grpc_status.ok()) {
    log(producer_id, "gRPC FAILED " + attempt + " status=" + grpc_status.error_message() + resumed);
  } else {
    log(producer_id, "upload " + attempt +
      " result=" + proto::UploadResult_Name(result.result()) +
      " video=" + result.video_id() + " queue_depth=" + std::to_string(result.queue_depth()) +
      " message=" + result.message() + resumed);
  }
  return grpc_status;
}

void upload_one(const ProducerConfig& cfg, proto::MediaUploadService::Stub& client,
                const std::string& producer_id, const fs::path& path) {
  const auto bytes = fs::file_size(path);
  if (bytes == 0) { log(producer_id, "skipping empty file " + path.string()); return; }
  const auto mtime = fs::last_write_time(path);
  const auto name = path.filename().string();
  std::string upload_id = media::source_upload_id(producer_id, path, bytes, mtime);
  std::optional<std::uint64_t> rejected_offset;
  for (int attempt = 0; attempt <= cfg.retries; ++attempt) {
    if (attempt > 0) std::this_thread::sleep_for(std::chrono::milliseconds(250 * attempt));
    if (fs::file_size(path) != bytes || fs::last_write_time(path) != mtime)
      throw std::runtime_error("Source file changed during upload: " + path.string());

    proto::StatusReply status;
    for (;;) {
      grpc::ClientContext context;
      context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(10));
      proto::StatusRequest request; request.set_upload_id(upload_id); request.set_include_partial(true);
      const auto rpc = client.GetUploadStatus(&context, request, &status);
      if (!rpc.ok()) {
        log(producer_id, "gRPC FAILED file=" + name + " resumed=false bytes_sent=0 status=" + rpc.error_message());
        break;
      }
      if (!status.found() || status.state() == "PARTIAL") {
        std::ifstream input(path, std::ios::binary);
        if (!input) throw std::runtime_error("Cannot read source file: " + path.string());
        std::uint64_t offset = 0;
        if (status.state() == "PARTIAL") {
          const auto received = status.received_bytes();
          bool prefix_matches = false;
          if (received <= bytes) {
            media::Sha256 hash;
            hash.read_prefix(input, received);
            prefix_matches = hash.finish() == status.partial_sha256();
          }
          if (!prefix_matches)
            log(producer_id, "partial prefix mismatch file=" + name + " restarting from byte 0");
          else if (received == rejected_offset)
            log(producer_id, "resume rejected file=" + name + " restarting from byte 0");
          else
            offset = received;
        }
        input.seekg(static_cast<std::streamoff>(offset));
        if (!input) throw std::runtime_error("Cannot seek source file: " + path.string());
        proto::UploadMetadata meta;
        meta.set_upload_id(upload_id); meta.set_producer_id(producer_id);
        meta.set_original_filename(name); meta.set_total_size_bytes(bytes); meta.set_resume_offset(offset);
        proto::UploadReply reply;
        if (!upload_attempt(cfg, client, meta, input, reply).ok()) break;
        if (offset > 0 && reply.result() == proto::INVALID_FILE && !rejected_offset) {
          // Recheck after a rejection. Another receiver may have advanced the prefix.
          rejected_offset = offset;
          continue;
        }
        return;
      }
      if (status.state() != "FAILED") {
        log(producer_id, "already recorded " + name + " state=" + status.state() +
          " video=" + status.video_id() + " resumed=false bytes_sent=0");
        return;
      }
      // Keep failed records and use a repeatable successor so that its stream can also resume.
      upload_id = media::sha256_hex(upload_id + "|retry|" + status.video_id());
      rejected_offset.reset();
    }
  }
}
void producer_worker(const ProducerConfig& cfg, std::size_t number,
                     const std::shared_ptr<grpc::Channel>& channel) {
  const auto id = "producer_" + std::to_string(number);
  const auto folder = cfg.source_root / id;
  if (!fs::exists(folder) || !fs::is_directory(folder)) {
    log(id, "folder missing/not a directory: " + folder.string()); return;
  }
  auto stub = proto::MediaUploadService::NewStub(channel);
  std::vector<fs::path> files;
  for (const auto& entry : fs::directory_iterator(folder))
    if (entry.is_regular_file() && video_extension(entry.path())) files.push_back(entry.path());
  std::sort(files.begin(), files.end());
  log(id, "started folder=" + folder.string() + " video_count=" + std::to_string(files.size()));
  for (const auto& file : files) {
    try { upload_one(cfg, *stub, id, file); }
    catch (const std::exception& e) { log(id, "FAILED " + file.string() + " error=" + e.what()); }
  }
  log(id, "finished");
}
}
int main(int argc, char** argv) {
  try {
    const auto config = options(argc, argv);
    log("main", "p=" + std::to_string(config.p) + " server=" + config.server +
      " source_root=" + config.source_root.string());
    auto channel = grpc::CreateChannel(config.server, grpc::InsecureChannelCredentials());
    std::vector<std::jthread> threads;
    for (std::size_t i = 1; i <= config.p; ++i)
      threads.emplace_back([&, i] { producer_worker(config, i, channel); });
    threads.clear(); // joins all producer threads
    log("main", "all producers finished");
  } catch (const std::exception& e) {
    std::cerr << "Producer error: " << e.what() << '\n'; return 1;
  }
}
