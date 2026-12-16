# Protocol sources

- `provider.proto` comes from [Ptah provider SDK v0.50.0](https://github.com/stokaro/ptah/blob/provider-sdk/v0.50.0/provider-sdk/protocol/experimental/provider.proto). It is covered by the repository's MIT license.
- The three `grpc_*.proto` files come from [go-plugin v1.8.0](https://github.com/hashicorp/go-plugin/tree/v1.8.0/internal/plugin). Their license is in [LICENSE.go-plugin](LICENSE.go-plugin).
- `health.proto` comes from [gRPC v1.78.0](https://github.com/grpc/grpc/blob/v1.78.0/src/proto/grpc/health/v1/health.proto). Its license is in [LICENSE.grpc](LICENSE.grpc).

Builds generate language bindings from these sources. The control messages match the go-plugin transport the Ptah SDK uses.
