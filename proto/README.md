# Shared protocol definitions

| File | Upstream source | License |
| --- | --- | --- |
| `provider.proto` | [Ptah provider SDK v0.50.0](https://github.com/stokaro/ptah/blob/provider-sdk/v0.50.0/provider-sdk/protocol/experimental/provider.proto) | [MIT](../LICENSE) |
| `grpc_broker.proto`, `grpc_controller.proto`, `grpc_stdio.proto` | [go-plugin v1.8.0](https://github.com/hashicorp/go-plugin/tree/v1.8.0/internal/plugin) | [MPL 2.0](LICENSE.go-plugin) |
| `health.proto` | [gRPC v1.78.0](https://github.com/grpc/grpc/blob/v1.78.0/src/proto/grpc/health/v1/health.proto) | [Apache 2.0](LICENSE.grpc) |

Builds generate language-specific bindings from these definitions. C++ uses
the health service built into gRPC. The other examples generate its bindings
from `health.proto`.

## Start the authenticated listener

A provider starts only when it receives the Ptah bootstrap cookie
`PTAH_PROVIDER_BOOTSTRAP=ptah-provider-experimental-1`, the parent process
ID in `PTAH_PROVIDER_PARENT_PID`, and the PEM client certificate in
`PLUGIN_CLIENT_CERT`. It binds a loopback listener on an assigned port,
generates its own certificate for `localhost`, and requires the client to
authenticate with the supplied certificate. The listener advertises HTTP/2
over TLS.

Once the listener is ready, print the following line followed by a newline
and flush standard output. Use the actual TCP port and unpadded standard
base64 of the DER-encoded server certificate.

```text
1|1|tcp|127.0.0.1:PORT|grpc|SERVER_CERTIFICATE
```

The examples write only that line to standard output. They serve health and
authenticated shutdown. Their broker and standard-I/O streams close normally
because they have no secondary connections or messages to forward. They also
watch the parent process and exit if it dies.

For the complete wire rules, see the [Ptah SDK bootstrap specification](https://github.com/stokaro/ptah/blob/provider-sdk/v0.50.0/provider-sdk/README.md#bootstrap-specification).
