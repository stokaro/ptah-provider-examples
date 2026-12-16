"""Serve the Python example over the Ptah go-plugin bootstrap."""

import asyncio
import base64
import ctypes
from datetime import datetime, timedelta, timezone
import os
from pathlib import Path
import socket
import ssl
import sys
from tempfile import TemporaryDirectory
from threading import Event, Thread

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import rsa
from cryptography.x509.oid import NameOID
from google.protobuf.message_factory import GetMessageClass
from grpclib.const import Cardinality, Handler
from grpclib.exceptions import GRPCError
from grpclib.server import Server

import grpc_broker_pb2 as broker_messages
import grpc_controller_pb2 as control_messages
import grpc_stdio_pb2 as stdio_messages
import health_pb2 as health_messages
import provider_pb2 as application
from provider import Provider


class Call:
    @staticmethod
    def abort(status, message):
        raise GRPCError(status, message)


class Transport:
    """Bind only the implemented services using the generated descriptors."""

    def __init__(self, provider, shutdown):
        self.handlers = {}
        application_service = application.DESCRIPTOR.services_by_name["Provider"]
        for name in ("Describe", "Open", "Close", "Inspect", "Render", "AnalyzeSQL", "Execute",
                     "TryLock", "CheckLock", "ReleaseLock"):
            self.register(application_service, name, self.unary(getattr(provider, name)))
        health_service = health_messages.DESCRIPTOR.services_by_name["Health"]
        self.register(health_service, "Check", self.health)
        self.register(health_service, "Watch", self.health, Cardinality.UNARY_STREAM)

        async def shutdown_call(stream):
            await stream.recv_message()
            await stream.send_message(control_messages.Empty())
            asyncio.get_running_loop().call_later(0.1, shutdown.set)

        self.register(control_messages.DESCRIPTOR.services_by_name["GRPCController"], "Shutdown", shutdown_call)
        self.register(broker_messages.DESCRIPTOR.services_by_name["GRPCBroker"], "StartStream",
                      self.no_secondary_channels, Cardinality.STREAM_STREAM)
        self.register(stdio_messages.DESCRIPTOR.services_by_name["GRPCStdio"], "StreamStdio",
                      self.no_stdio, Cardinality.UNARY_STREAM)

    def register(self, service, name, handler, cardinality=Cardinality.UNARY_UNARY):
        method = service.methods_by_name[name]
        self.handlers[f"/{service.full_name}/{name}"] = Handler(
            handler, cardinality, GetMessageClass(method.input_type), GetMessageClass(method.output_type)
        )

    def __mapping__(self):
        return self.handlers

    @staticmethod
    def unary(method):
        async def invoke(stream):
            request = await stream.recv_message()
            await stream.send_message(method(request, Call()))
        return invoke

    @staticmethod
    async def health(stream):
        await stream.recv_message()
        await stream.send_message(health_messages.HealthCheckResponse(status=health_messages.HealthCheckResponse.SERVING))

    @staticmethod
    async def no_secondary_channels(stream):
        # This provider dispenses no subsidiary connections.
        return

    @staticmethod
    async def no_stdio(stream):
        await stream.recv_message()


def server_identity():
    key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
    name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "localhost")])
    now = datetime.now(timezone.utc)
    certificate = (
        x509.CertificateBuilder()
        .subject_name(name)
        .issuer_name(name)
        .public_key(key.public_key())
        .serial_number(x509.random_serial_number())
        .not_valid_before(now - timedelta(minutes=5))
        .not_valid_after(now + timedelta(days=1))
        .add_extension(x509.SubjectAlternativeName([x509.DNSName("localhost")]), critical=False)
        .sign(key, hashes.SHA256())
    )
    pem_key = key.private_bytes(
        serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption()
    )
    return pem_key, certificate


def watch_parent(parent, shutdown):
    if os.name == "nt":
        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel.OpenProcess.argtypes = (ctypes.c_ulong, ctypes.c_int, ctypes.c_ulong)
        kernel.OpenProcess.restype = ctypes.c_void_p
        kernel.WaitForSingleObject.argtypes = (ctypes.c_void_p, ctypes.c_ulong)
        kernel.CloseHandle.argtypes = (ctypes.c_void_p,)
        handle = kernel.OpenProcess(0x00100000, 0, parent)
        if handle:
            try:
                while not shutdown.wait(0.25):
                    if kernel.WaitForSingleObject(handle, 0) != 0x102:
                        break
            finally:
                kernel.CloseHandle(handle)
        shutdown.set()
        return

    # A one-file bootloader can be the immediate parent. The supplied PID
    # identifies Ptah itself, and losing either process ends the server.
    immediate_parent = os.getppid()
    while not shutdown.wait(0.25):
        try:
            os.kill(parent, 0)
            if os.getppid() == immediate_parent:
                continue
        except OSError:
            pass
        shutdown.set()
        return


def tls_context(client_cert, key, certificate):
    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.minimum_version = ssl.TLSVersion.TLSv1_2
    tls.verify_mode = ssl.CERT_REQUIRED
    tls.load_verify_locations(cadata=client_cert)
    tls.set_alpn_protocols(["h2"])
    with TemporaryDirectory(prefix="ptah-python-tls-") as temp:
        key_file = Path(temp) / "key.pem"
        key_file.write_bytes(key)
        key_file.chmod(0o600)
        cert_file = Path(temp) / "cert.pem"
        cert_file.write_bytes(certificate.public_bytes(serialization.Encoding.PEM))
        tls.load_cert_chain(cert_file, key_file)
    return tls


async def main():
    client_cert = os.environ.get("PLUGIN_CLIENT_CERT", "")
    parent = int(os.environ.get("PTAH_PROVIDER_PARENT_PID", "0"))
    if not client_cert or parent <= 1 or os.environ.get("PTAH_PROVIDER_BOOTSTRAP") != "ptah-provider-experimental-1":
        raise ValueError("Ptah's authenticated bootstrap is required")

    key, certificate = server_identity()
    tls = tls_context(client_cert, key, certificate)
    shutdown = Event()
    provider = Provider()
    server = Server([Transport(provider, shutdown)])
    listener = socket.socket()
    listener.bind(("127.0.0.1", 0))
    port = listener.getsockname()[1]
    await server.start(sock=listener, ssl=tls)
    Thread(target=watch_parent, args=(parent, shutdown), daemon=True).start()
    certificate_field = base64.b64encode(certificate.public_bytes(serialization.Encoding.DER)).decode("ascii").rstrip("=")
    print(f"1|1|tcp|127.0.0.1:{port}|grpc|{certificate_field}", flush=True)
    await asyncio.to_thread(shutdown.wait)
    server.close()
    await server.wait_closed()
    provider.close_all()


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except (ValueError, OSError, RuntimeError):
        sys.stderr.write("The Python provider could not start its authenticated transport.\n")
        raise SystemExit(1)
