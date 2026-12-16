#include <grpcpp/grpcpp.h>
#include <grpcpp/health_check_service_interface.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/x509v3.h>
#include <signal.h>
#include <unistd.h>

#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

#include "grpc_broker.grpc.pb.h"
#include "grpc_controller.grpc.pb.h"
#include "grpc_stdio.grpc.pb.h"
#include "provider.h"

namespace {
using namespace std::chrono_literals;

void require(bool condition) {
  if (!condition) throw std::runtime_error("could not initialize the authenticated server");
}

std::string env(const char* name) {
  const char* value = std::getenv(name);
  return value == nullptr ? std::string() : value;
}

bool running(pid_t pid) {
  return pid > 1 && kill(pid, 0) == 0;
}

struct Identity {
  grpc::SslServerCredentialsOptions::PemKeyCertPair pem;
  std::string encoded_der;
};

Identity create_identity() {
  std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> generator(
      EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr), EVP_PKEY_CTX_free);
  EVP_PKEY* private_key = nullptr;
  require(generator && EVP_PKEY_keygen_init(generator.get()) == 1 &&
          EVP_PKEY_CTX_set_rsa_keygen_bits(generator.get(), 2048) == 1 &&
          EVP_PKEY_keygen(generator.get(), &private_key) == 1);
  std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(private_key, EVP_PKEY_free);
  std::unique_ptr<X509, decltype(&X509_free)> certificate(X509_new(), X509_free);
  std::uint64_t serial = 0;
  require(certificate && RAND_bytes(reinterpret_cast<unsigned char*>(&serial), sizeof(serial)) == 1);
  auto* cert = certificate.get();
  auto* subject = X509_get_subject_name(cert);
  require(X509_set_version(cert, 2) == 1 && ASN1_INTEGER_set_uint64(X509_get_serialNumber(cert), serial | 1) == 1 &&
          X509_gmtime_adj(X509_getm_notBefore(cert), -300) && X509_gmtime_adj(X509_getm_notAfter(cert), 86400) &&
          X509_set_pubkey(cert, key.get()) == 1 &&
          X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC,
              reinterpret_cast<const unsigned char*>("localhost"), -1, -1, 0) == 1 &&
          X509_set_issuer_name(cert, subject) == 1);
  std::unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)> alternate_name(
      X509V3_EXT_conf_nid(nullptr, nullptr, NID_subject_alt_name, "DNS:localhost"), X509_EXTENSION_free);
  require(alternate_name && X509_add_ext(cert, alternate_name.get(), -1) == 1 &&
          X509_sign(cert, key.get(), EVP_sha256()) > 0);

  std::unique_ptr<BIO, decltype(&BIO_free)> key_buffer(BIO_new(BIO_s_mem()), BIO_free);
  std::unique_ptr<BIO, decltype(&BIO_free)> cert_buffer(BIO_new(BIO_s_mem()), BIO_free);
  require(key_buffer && cert_buffer &&
          PEM_write_bio_PrivateKey(key_buffer.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr) == 1 &&
          PEM_write_bio_X509(cert_buffer.get(), cert) == 1);
  char* pem_key = nullptr;
  char* pem_cert = nullptr;
  const auto key_size = BIO_get_mem_data(key_buffer.get(), &pem_key);
  const auto cert_size = BIO_get_mem_data(cert_buffer.get(), &pem_cert);
  const int der_size = i2d_X509(cert, nullptr);
  require(key_size > 0 && cert_size > 0 && der_size > 0);
  std::vector<unsigned char> der(der_size);
  auto* output = der.data();
  require(i2d_X509(cert, &output) == der_size);
  std::string encoded(4 * ((der_size + 2) / 3) + 1, '\0');
  auto length = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(encoded.data()), der.data(), der_size);
  require(length > 0);
  while (length > 0 && encoded[length - 1] == '=') --length;
  encoded.resize(length);
  return {{std::string(pem_key, key_size), std::string(pem_cert, cert_size)}, std::move(encoded)};
}

class Controller final : public plugin::GRPCController::Service {
 public:
  grpc::Status Shutdown(grpc::ServerContext*, const plugin::Empty*, plugin::Empty*) override {
    {
      std::scoped_lock lock(mutex_);
      stop_ = true;
    }
    changed_.notify_one();
    return grpc::Status::OK;
  }

  void wait_for_stop(pid_t parent) {
    std::unique_lock lock(mutex_);
    while (!stop_ && running(parent)) {
      changed_.wait_for(lock, 250ms);
    }
  }

 private:
  std::mutex mutex_;
  std::condition_variable changed_;
  bool stop_ = false;
};

class Broker final : public plugin::GRPCBroker::Service {
 public:
  grpc::Status StartStream(grpc::ServerContext*,
      grpc::ServerReaderWriter<plugin::ConnInfo, plugin::ConnInfo>*) override {
    return grpc::Status::OK;
  }
};

class Stdio final : public plugin::GRPCStdio::Service {
 public:
  grpc::Status StreamStdio(grpc::ServerContext*, const google::protobuf::Empty*,
                          grpc::ServerWriter<plugin::StdioData>*) override {
    return grpc::Status::OK;
  }
};

int serve() {
  const auto cookie = env("PTAH_PROVIDER_BOOTSTRAP");
  const auto host = env("PLUGIN_CLIENT_CERT");
  const auto parent_string = env("PTAH_PROVIDER_PARENT_PID");
  pid_t parent = 0;
  const auto end = parent_string.data() + parent_string.size();
  const auto parsed = std::from_chars(parent_string.data(), end, parent);
  require(cookie == "ptah-provider-experimental-1" && !host.empty() && parsed.ptr == end &&
          parsed.ec == std::errc{} && running(parent));
  const auto identity = create_identity();
  grpc::SslServerCredentialsOptions tls(GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY);
  tls.pem_root_certs = host;
  tls.pem_key_cert_pairs.push_back(identity.pem);

  grpc::EnableDefaultHealthCheckService(true);
  grpc::ServerBuilder builder;
  SqliteProvider provider;
  Controller controller;
  Broker broker;
  Stdio stdio;
  int port = 0;
  builder.AddListeningPort("127.0.0.1:0", grpc::SslServerCredentials(tls), &port);
  builder.RegisterService(&provider);
  builder.RegisterService(&controller);
  builder.RegisterService(&broker);
  builder.RegisterService(&stdio);
  auto server = builder.BuildAndStart();
  require(server && port > 0);
  std::cout << "1|1|tcp|127.0.0.1:" << port << "|grpc|" << identity.encoded_der << std::endl;
  controller.wait_for_stop(parent);
  server->Shutdown(std::chrono::system_clock::now() + 1s);
  server->Wait();
  return 0;
}
}  // namespace

int main() {
  try {
    return serve();
  } catch (const std::exception&) {
    std::cerr << "The C++ provider could not start its authenticated transport.\n";
    return 1;
  }
}
