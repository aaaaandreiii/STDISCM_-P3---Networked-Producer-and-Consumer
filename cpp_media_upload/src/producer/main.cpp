#include "producer/upload.hpp"
#include <grpcpp/grpcpp.h>
#include <algorithm>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
namespace fs = std::filesystem;
namespace proto = mediaupload::v1;
namespace {
struct ProducerConfig : media::UploadOptions {
  std::string server = "127.0.0.1:50051";
  fs::path source_root = "./samples";
  std::size_t p = 2;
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
void producer_worker(const ProducerConfig& cfg, std::size_t number,
                     const std::shared_ptr<grpc::Channel>& channel) {
  const auto id = "producer_" + std::to_string(number);
  const auto folder = cfg.source_root / id;
  if (!fs::exists(folder) || !fs::is_directory(folder)) {
    media::producer_log(id, "folder missing/not a directory: " + folder.string()); return;
  }
  auto stub = proto::MediaUploadService::NewStub(channel);
  std::vector<fs::path> files;
  for (const auto& entry : fs::directory_iterator(folder))
    if (entry.is_regular_file() && media::video_extension(entry.path())) files.push_back(entry.path());
  std::sort(files.begin(), files.end());
  media::producer_log(id, "started folder=" + folder.string() + " video_count=" + std::to_string(files.size()));
  for (const auto& file : files) {
    try { media::upload_file(cfg, *stub, id, file); }
    catch (const std::exception& e) { media::producer_log(id, "FAILED " + file.string() + " error=" + e.what()); }
  }
  media::producer_log(id, "finished");
}
}
int main(int argc, char** argv) {
  try {
    const auto config = options(argc, argv);
    media::producer_log("main", "p=" + std::to_string(config.p) + " server=" + config.server +
      " source_root=" + config.source_root.string());
    auto channel = grpc::CreateChannel(config.server, grpc::InsecureChannelCredentials());
    std::vector<std::jthread> threads;
    for (std::size_t i = 1; i <= config.p; ++i)
      threads.emplace_back([&, i] { producer_worker(config, i, channel); });
    threads.clear(); // joins all producer threads
    media::producer_log("main", "all producers finished");
  } catch (const std::exception& e) {
    std::cerr << "Producer error: " << e.what() << '\n'; return 1;
  }
}
