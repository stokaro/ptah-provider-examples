using System.Diagnostics;
using System.Net;
using System.Security.Cryptography;
using System.Security.Cryptography.X509Certificates;
using Grpc.Core;
using Grpc.Health.V1;
using Microsoft.AspNetCore.Hosting.Server;
using Microsoft.AspNetCore.Hosting.Server.Features;
using Microsoft.AspNetCore.Server.Kestrel.Core;
using Microsoft.AspNetCore.Server.Kestrel.Https;

var certificatePem = Environment.GetEnvironmentVariable("PLUGIN_CLIENT_CERT");
if (Environment.GetEnvironmentVariable("PTAH_PROVIDER_BOOTSTRAP") != "ptah-provider-experimental-1" ||
    string.IsNullOrEmpty(certificatePem) ||
    !int.TryParse(Environment.GetEnvironmentVariable("PTAH_PROVIDER_PARENT_PID"), out var parentId) ||
    parentId <= 1)
{
    Console.Error.WriteLine("Ptah's authenticated bootstrap is required.");
    return 1;
}

try
{
    SQLitePCL.Batteries_V2.Init();
    using var parent = Process.GetProcessById(parentId);
    if (parent.HasExited) return 1;
    using var host = X509Certificate2.CreateFromPem(certificatePem);
    using var key = RSA.Create(2048);
    var request = new CertificateRequest("CN=localhost", key, HashAlgorithmName.SHA256, RSASignaturePadding.Pkcs1);
    var subjectAlternateName = new SubjectAlternativeNameBuilder();
    subjectAlternateName.AddDnsName("localhost");
    request.CertificateExtensions.Add(subjectAlternateName.Build());
    using var identity = request.CreateSelfSigned(DateTimeOffset.UtcNow.AddMinutes(-5), DateTimeOffset.UtcNow.AddDays(1));

    var builder = WebApplication.CreateSlimBuilder();
    builder.Logging.ClearProviders();
    builder.Services.AddGrpc();
    builder.Services.AddSingleton<SqliteProvider>();
    builder.WebHost.ConfigureKestrel(server => server.Listen(IPAddress.Loopback, 0, listener =>
    {
        listener.Protocols = HttpProtocols.Http2;
        listener.UseHttps(new HttpsConnectionAdapterOptions
        {
            ServerCertificate = identity,
            ClientCertificateMode = ClientCertificateMode.RequireCertificate,
            ClientCertificateValidation = (certificate, _, _) =>
                certificate.NotBefore.ToUniversalTime() <= DateTime.UtcNow &&
                certificate.NotAfter.ToUniversalTime() >= DateTime.UtcNow &&
                CryptographicOperations.FixedTimeEquals(certificate.RawData, host.RawData),
        });
    }));

    await using var app = builder.Build();
    app.MapGrpcService<SqliteProvider>();
    app.MapGrpcService<HealthService>();
    app.MapGrpcService<ControllerService>();
    app.MapGrpcService<BrokerService>();
    app.MapGrpcService<StdioService>();

    await app.StartAsync();
    var lifetime = app.Lifetime;
    using var stopped = CancellationTokenSource.CreateLinkedTokenSource(lifetime.ApplicationStopping);
    var watch = WatchParent(parent, lifetime, stopped.Token);
    var addresses = app.Services.GetRequiredService<IServer>().Features.Get<IServerAddressesFeature>()!;
    var endpoint = new Uri(addresses.Addresses.Single());
    Console.WriteLine($"1|1|tcp|127.0.0.1:{endpoint.Port}|grpc|{Convert.ToBase64String(identity.RawData).TrimEnd('=')}");
    await app.WaitForShutdownAsync();
    await watch;
    return 0;
}
catch (Exception)
{
    Console.Error.WriteLine("The C# provider could not start its authenticated transport.");
    return 1;
}

static async Task WatchParent(Process parent, IHostApplicationLifetime lifetime, CancellationToken stopped)
{
    try
    {
        await parent.WaitForExitAsync(stopped);
        lifetime.StopApplication();
    }
    catch (OperationCanceledException) when (stopped.IsCancellationRequested)
    {
    }
}

sealed class HealthService : Health.HealthBase
{
    public override Task<HealthCheckResponse> Check(HealthCheckRequest request, ServerCallContext context) =>
        Task.FromResult(Serving());

    public override async Task Watch(HealthCheckRequest request, IServerStreamWriter<HealthCheckResponse> stream,
        ServerCallContext context) => await stream.WriteAsync(Serving());

    private static HealthCheckResponse Serving() => new() { Status = HealthCheckResponse.Types.ServingStatus.Serving };
}

sealed class ControllerService(IHostApplicationLifetime lifetime) : Plugin.GRPCController.GRPCControllerBase
{
    public override Task<Plugin.Empty> Shutdown(Plugin.Empty request, ServerCallContext context)
    {
        // Kestrel drains the active RPC while stopping.
        lifetime.StopApplication();
        return Task.FromResult(new Plugin.Empty());
    }
}

sealed class BrokerService : Plugin.GRPCBroker.GRPCBrokerBase
{
    public override Task StartStream(IAsyncStreamReader<Plugin.ConnInfo> request,
        IServerStreamWriter<Plugin.ConnInfo> response, ServerCallContext context) => Task.CompletedTask;
}

sealed class StdioService : Plugin.GRPCStdio.GRPCStdioBase
{
    public override Task StreamStdio(Google.Protobuf.WellKnownTypes.Empty request,
        IServerStreamWriter<Plugin.StdioData> response, ServerCallContext context) => Task.CompletedTask;
}
