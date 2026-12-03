#include "common/queue.hpp"
#include "common/util.hpp"
#include "producer/upload.hpp"
#include <drogon/drogon.h>
#include <drogon/utils/Utilities.h>
#include <grpcpp/grpcpp.h>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace fs = std::filesystem;
namespace proto = mediaupload::v1;
namespace {
using namespace drogon;
using Callback = std::function<void(const HttpResponsePtr&)>;

struct Config {
  std::string bind = "127.0.0.1", server = "127.0.0.1:50051", origin;
  fs::path spool = "/tmp/mediadock-browser-upload";
  std::uint16_t port = 8082;
  std::size_t max_bytes = 128 * 1024 * 1024;
};

unsigned long bounded_number(const std::string& value, unsigned long max) {
  std::size_t used = 0;
  const auto number = std::stoul(value, &used);
  if (used != value.size() || number < 1 || number > max)
    throw std::invalid_argument("Invalid numeric option: " + value);
  return number;
}
Config options(int argc, char** argv) {
  Config cfg;
  for (int i = 1; i < argc; ++i) {
    const std::string flag(argv[i]);
    if (flag == "--help") {
      std::cout << "media_web_upload --origin SCHEME://HOST:PORT [--bind HOST] [--port N]\n"
                   "                 [--server HOST:PORT] [--max-mb N] [--spool PATH]\n";
      std::exit(0);
    }
    if (i + 1 >= argc) throw std::invalid_argument("Missing value for " + flag);
    const std::string value(argv[++i]);
    if (flag == "--bind") cfg.bind = value;
    else if (flag == "--port") cfg.port = static_cast<std::uint16_t>(bounded_number(value, 65535));
    else if (flag == "--server") cfg.server = value;
    else if (flag == "--origin") cfg.origin = value;
    else if (flag == "--max-mb") cfg.max_bytes = bounded_number(value, 512) * 1024 * 1024;
    else if (flag == "--spool") cfg.spool = value;
    else throw std::invalid_argument("Unknown option " + flag);
  }
  const auto authority = cfg.origin.find("://");
  if (!(cfg.origin.starts_with("http://") || cfg.origin.starts_with("https://")) ||
      cfg.origin.size() == authority + 3 ||
      cfg.origin.find_first_of("/?#@ \t\r\n", authority + 3) != std::string::npos)
    throw std::invalid_argument("--origin must be the exact HTTP(S) gallery origin, without a path");
  return cfg;
}

class StagedFile {
 public:
  explicit StagedFile(const fs::path& spool) : dir_(spool / media::random_hex()) {
    if (!fs::create_directory(dir_)) throw std::runtime_error("Cannot create upload staging directory");
  }
  ~StagedFile() { std::error_code error; fs::remove_all(dir_, error); }
  StagedFile(const StagedFile&) = delete;
  StagedFile& operator=(const StagedFile&) = delete;
  fs::path path(const std::string& filename) const { return dir_ / filename; }
 private:
  fs::path dir_;
};

void cors(const HttpResponsePtr& response, const std::string& origin) {
  response->addHeader("Access-Control-Allow-Origin", origin);
  response->addHeader("Vary", "Origin");
  response->addHeader("Cache-Control", "no-store");
}
HttpResponsePtr reply(HttpStatusCode code, const std::string& origin, const std::string& result,
                      const std::string& message, const std::string& video_id = {}) {
  Json::Value data;
  data["result"] = result;
  data["message"] = message;
  data["video_id"] = video_id;
  auto response = HttpResponse::newHttpJsonResponse(data);
  response->setStatusCode(code);
  if (!origin.empty()) cors(response, origin);
  return response;
}
HttpStatusCode status_code(proto::UploadResult result) {
  switch (result) {
    case proto::QUEUED: return k202Accepted;
    case proto::ALREADY_ACCEPTED:
    case proto::DUPLICATE: return k200OK;
    case proto::INVALID_FILE: return k422UnprocessableEntity;
    case proto::QUEUE_FULL:
    case proto::SERVER_BUSY: return k503ServiceUnavailable;
    default: return k502BadGateway;
  }
}
}

int main(int argc, char** argv) try {
  const auto cfg = options(argc, argv);
  fs::create_directories(cfg.spool);
  const auto spool = fs::absolute(cfg.spool);
  const auto client = proto::MediaUploadService::NewStub(
      grpc::CreateChannel(cfg.server, grpc::InsecureChannelCredentials()));
  media::BoundedQueue<std::function<void()>> jobs(1);
  std::jthread worker([&] {
    while (auto job = jobs.pop()) (*job)();
  });
  try {
    // Drogon generates OPTIONS replies before the route handler. Apply the
    // exact-origin policy first, for both the preflight and the upload.
    app().registerSyncAdvice([&](const HttpRequestPtr& request) -> HttpResponsePtr {
      if (request->path() != "/uploads" || (request->method() != Options && request->method() != Post))
        return {};
      if (request->getHeader("origin") != cfg.origin)
        return reply(k403Forbidden, {}, "FORBIDDEN", "Gallery origin is not allowed");
      if (request->method() == Post) return {};
      auto response = HttpResponse::newHttpResponse();
      response->setStatusCode(k204NoContent);
      cors(response, cfg.origin);
      response->addHeader("Access-Control-Allow-Methods", "POST");
      response->addHeader("Access-Control-Allow-Headers", "Content-Type, X-Filename");
      return response;
    });
    app().registerHandler("/uploads", [&](const HttpRequestPtr& request, Callback&& callback) {
      if (request->getHeader("content-type") != "application/octet-stream") {
        callback(reply(k415UnsupportedMediaType, cfg.origin, "INVALID_FILE", "Expected a raw video body"));
        return;
      }
      const auto body = request->body();
      const auto raw_name = utils::urlDecode(request->getHeader("x-filename"));
      const auto filename = media::safe_filename(raw_name);
      if (raw_name != filename || !media::video_extension(filename) || body.empty()) {
        callback(reply(k400BadRequest, cfg.origin, "INVALID_FILE",
                       "Choose a nonempty MP4, MOV, MKV, or WebM file with a valid filename"));
        return;
      }
      if (body.size() > cfg.max_bytes) {
        callback(reply(k413RequestEntityTooLarge, cfg.origin, "INVALID_FILE", "Video exceeds the upload size limit"));
        return;
      }
      if (!jobs.try_push([&, request, callback, filename] {
        try {
          StagedFile staged(spool);
          const auto path = staged.path(filename);
          std::ofstream output(path, std::ios::binary);
          const auto bytes = request->body();
          output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
          output.close();
          if (!output) throw std::runtime_error("Cannot stage video");
          const media::UploadOptions upload{.deadline_seconds = 180, .retries = 3};
          const auto outcome = media::upload_file(upload, *client, "producer_web", path);
          if (!outcome.transport.ok()) {
            callback(reply(k502BadGateway, cfg.origin, "TRANSPORT_ERROR", "Could not transfer the video to the Consumer"));
            return;
          }
          const auto& result = outcome.reply;
          callback(reply(status_code(result.result()), cfg.origin, proto::UploadResult_Name(result.result()),
                         result.message(), result.video_id()));
        } catch (const std::exception& error) {
          media::producer_log("web-upload", error.what());
          callback(reply(k500InternalServerError, cfg.origin, "SERVER_ERROR", "Could not stage or send the video"));
        }
      })) callback(reply(k503ServiceUnavailable, cfg.origin, "SERVER_BUSY", "Producer is busy. Try again shortly."));
    }, {Post});
    media::producer_log("web-upload", "HTTP=" + cfg.bind + ":" + std::to_string(cfg.port) +
      " consumer=" + cfg.server + " origin=" + cfg.origin);
    app().setUploadPath((spool / "http").string())
      .setClientMaxMemoryBodySize(64 * 1024)
      .setClientMaxBodySize(cfg.max_bytes)
      .setMaxConnectionNum(8)
      .setThreadNum(2)
      .addListener(cfg.bind, cfg.port)
      .run();
  } catch (...) {
    jobs.close();
    throw;
  }
  jobs.close();
} catch (const std::exception& error) {
  std::cerr << "Browser upload service error: " << error.what() << '\n';
  return 1;
}
