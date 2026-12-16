#pragma once

#include <memory>

#include "provider.grpc.pb.h"

class SqliteProvider final : public ptah::provider::experimental::Provider::Service {
 public:
  SqliteProvider();
  ~SqliteProvider() override;

  grpc::Status Describe(grpc::ServerContext*, const ptah::provider::experimental::DescribeRequest*,
                        ptah::provider::experimental::Description*) override;
  grpc::Status Open(grpc::ServerContext*, const ptah::provider::experimental::OpenRequest*,
                    ptah::provider::experimental::Session*) override;
  grpc::Status Close(grpc::ServerContext*, const ptah::provider::experimental::CloseRequest*,
                     ptah::provider::experimental::Empty*) override;
  grpc::Status Inspect(grpc::ServerContext*, const ptah::provider::experimental::InspectRequest*,
                       ptah::provider::experimental::Schema*) override;
  grpc::Status Render(grpc::ServerContext*, const ptah::provider::experimental::RenderRequest*,
                      ptah::provider::experimental::RenderResult*) override;
  grpc::Status AnalyzeSQL(grpc::ServerContext*, const ptah::provider::experimental::AnalyzeSQLRequest*,
                          ptah::provider::experimental::SQLAnalysis*) override;
  grpc::Status Execute(grpc::ServerContext*, const ptah::provider::experimental::ExecuteRequest*,
                       ptah::provider::experimental::Execution*) override;
  grpc::Status TryLock(grpc::ServerContext*, const ptah::provider::experimental::LockRequest*,
                       ptah::provider::experimental::LockResult*) override;
  grpc::Status CheckLock(grpc::ServerContext*, const ptah::provider::experimental::LockRequest*,
                         ptah::provider::experimental::LockResult*) override;
  grpc::Status ReleaseLock(grpc::ServerContext*, const ptah::provider::experimental::LockRequest*,
                           ptah::provider::experimental::LockResult*) override;

 private:
  class State;
  std::unique_ptr<State> state_;
};
