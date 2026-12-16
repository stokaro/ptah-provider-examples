import { randomBytes, X509Certificate } from "node:crypto";
import { getAsset } from "node:sea";
import * as grpc from "@grpc/grpc-js";
import { loadFileDescriptorSetFromBuffer } from "@grpc/proto-loader";
import forge from "node-forge";
import { Provider, unary } from "./provider";

function identity() {
  const keys = forge.pki.rsa.generateKeyPair(2048);
  const certificate = forge.pki.createCertificate();
  certificate.publicKey = keys.publicKey;
  certificate.serialNumber = `01${randomBytes(16).toString("hex")}`;
  certificate.validity.notBefore = new Date(Date.now() - 300_000);
  certificate.validity.notAfter = new Date(Date.now() + 86_400_000);
  const subject = [{ name: "commonName", value: "localhost" }];
  certificate.setSubject(subject);
  certificate.setIssuer(subject);
  certificate.setExtensions([{ name: "subjectAltName", altNames: [{ type: 2, value: "localhost" }] }]);
  certificate.sign(keys.privateKey, forge.md.sha256.create());
  return {
    private_key: Buffer.from(forge.pki.privateKeyToPem(keys.privateKey)),
    cert_chain: Buffer.from(forge.pki.certificateToPem(certificate)),
  };
}

function running(pid: number): boolean {
  try {
    process.kill(pid, 0);
    return true;
  } catch {
    return false;
  }
}

async function main() {
  const clientCertificate = process.env.PLUGIN_CLIENT_CERT;
  const parent = Number(process.env.PTAH_PROVIDER_PARENT_PID);
  if (!clientCertificate || !Number.isSafeInteger(parent) || parent <= 1 ||
      process.env.PTAH_PROVIDER_BOOTSTRAP !== "ptah-provider-experimental-1" || !running(parent)) {
    throw new Error("Ptah's authenticated bootstrap is required");
  }
  const serverIdentity = identity();
  const credentials = grpc.ServerCredentials.createSsl(Buffer.from(clientCertificate), [serverIdentity], true);
  const descriptor = loadFileDescriptorSetFromBuffer(Buffer.from(getAsset("protocol")), { enums: String });
  const server = new grpc.Server();
  const provider = new Provider();
  const attach = (name: string, handler: grpc.UntypedServiceImplementation) => {
    server.addService(descriptor[name] as grpc.ServiceDefinition, handler);
  };
  attach("ptah.provider.experimental.Provider", provider.handlers());
  attach("grpc.health.v1.Health", {
    Check: unary(() => ({ status: "SERVING" })),
    Watch: (call: grpc.ServerWritableStream<unknown, object>) => {
      call.write({ status: "SERVING" });
      call.end();
    },
  });
  let stopping = false;
  const stop = () => {
    if (stopping) return;
    stopping = true;
    clearInterval(watch);
    server.forceShutdown();
    provider.closeAll();
  };
  attach("plugin.GRPCController", { Shutdown: unary(() => { setTimeout(stop, 100); return {}; }) });
  attach("plugin.GRPCBroker", { StartStream: (call: grpc.ServerDuplexStream<unknown, unknown>) => call.end() });
  attach("plugin.GRPCStdio", { StreamStdio: (call: grpc.ServerWritableStream<unknown, unknown>) => call.end() });
  const port = await new Promise<number>((resolve, reject) => {
    server.bindAsync("127.0.0.1:0", credentials, (error, port) => error ? reject(error) : resolve(port));
  });
  const watch = setInterval(() => { if (!running(parent)) stop(); }, 250);
  const der = new X509Certificate(serverIdentity.cert_chain).raw.toString("base64").replace(/=+$/, "");
  process.stdout.write(`1|1|tcp|127.0.0.1:${port}|grpc|${der}\n`);
}

main().catch(() => {
  process.stderr.write("The TypeScript provider could not start its authenticated transport.\n");
  process.exitCode = 1;
});
