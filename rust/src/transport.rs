use std::env;
use std::error::Error;
use std::io::{self, Write};
use std::pin::Pin;
use std::sync::Arc;
use std::task::{Context, Poll};
use std::time::Duration;

use base64::Engine;
use openssl::asn1::{Asn1Integer, Asn1Time};
use openssl::bn::{BigNum, MsbOption};
use openssl::hash::MessageDigest;
use openssl::pkey::PKey;
use openssl::rsa::Rsa;
use openssl::ssl::{Ssl, SslAcceptor, SslMethod, SslVerifyMode};
use openssl::x509::{X509, X509NameBuilder, extension::SubjectAlternativeName};
use tokio::io::{AsyncRead, AsyncWrite, ReadBuf};
use tokio::net::{TcpListener, TcpStream};
use tokio::sync::Notify;
use tokio::time::{interval, sleep, timeout};
use tokio_openssl::SslStream;
use tokio_stream::wrappers::ReceiverStream;
use tonic::transport::server::Connected;
use tonic::{Request, Response, Status, Streaming, transport::Server};

use crate::health::{
    HealthCheckRequest, HealthCheckResponse, health_check_response, health_server,
};
use crate::plugin::{
    ConnInfo, Empty, StdioData, grpc_broker_server, grpc_controller_server, grpc_stdio_server,
};
use crate::protocol::provider_server::ProviderServer;
use crate::provider::SqliteProvider;

pub async fn serve() -> Result<(), Box<dyn Error>> {
    let parent: libc::pid_t = env::var("PTAH_PROVIDER_PARENT_PID")?.parse()?;
    if env::var("PTAH_PROVIDER_BOOTSTRAP")? != "ptah-provider-experimental-1" || !running(parent) {
        return Err("Ptah's authenticated bootstrap is required".into());
    }
    let host = X509::from_pem(env::var("PLUGIN_CLIENT_CERT")?.as_bytes())?;
    let (tls, certificate) = authenticated_tls(host)?;
    let socket = TcpListener::bind("127.0.0.1:0").await?;
    let port = socket.local_addr()?.port();
    let shutdown = Arc::new(Notify::new());
    let parent_shutdown = Arc::clone(&shutdown);
    tokio::spawn(async move {
        let mut tick = interval(Duration::from_millis(250));
        loop {
            tick.tick().await;
            if !running(parent) {
                parent_shutdown.notify_one();
                return;
            }
        }
    });
    let encoded = base64::engine::general_purpose::STANDARD_NO_PAD.encode(certificate.to_der()?);
    {
        let mut stdout = io::stdout().lock();
        writeln!(stdout, "1|1|tcp|127.0.0.1:{port}|grpc|{encoded}")?;
        stdout.flush()?;
    }
    let (connections, receiver) = tokio::sync::mpsc::channel(16);
    let listener = tokio::spawn(async move {
        let capacity = Arc::new(tokio::sync::Semaphore::new(16));
        while let Ok((stream, _)) = socket.accept().await {
            let Ok(permit) = Arc::clone(&capacity).try_acquire_owned() else {
                continue;
            };
            let connections = connections.clone();
            let ssl = match Ssl::new(tls.context()) {
                Ok(ssl) => ssl,
                Err(_) => continue,
            };
            tokio::spawn(async move {
                let _permit = permit;
                if let Ok(mut stream) = SslStream::new(ssl, stream) {
                    if matches!(
                        timeout(Duration::from_secs(3), Pin::new(&mut stream).accept()).await,
                        Ok(Ok(()))
                    ) {
                        let _ = connections
                            .send(Ok::<_, io::Error>(TlsStream(stream)))
                            .await;
                    }
                }
            });
        }
    });
    let control = Controller(Arc::clone(&shutdown));
    Server::builder()
        .add_service(ProviderServer::new(SqliteProvider::default()))
        .add_service(health_server::HealthServer::new(Health))
        .add_service(grpc_controller_server::GrpcControllerServer::new(control))
        .add_service(grpc_broker_server::GrpcBrokerServer::new(Broker))
        .add_service(grpc_stdio_server::GrpcStdioServer::new(Stdio))
        .serve_with_incoming_shutdown(ReceiverStream::new(receiver), shutdown.notified())
        .await?;
    listener.abort();
    Ok(())
}

fn running(pid: libc::pid_t) -> bool {
    // Signal 0 tests whether the named POSIX process exists without sending a signal.
    pid > 1 && unsafe { libc::kill(pid, 0) == 0 }
}

fn authenticated_tls(host: X509) -> Result<(SslAcceptor, X509), Box<dyn Error>> {
    let key = PKey::from_rsa(Rsa::generate(2048)?)?;
    let mut name = X509NameBuilder::new()?;
    name.append_entry_by_text("CN", "localhost")?;
    let name = name.build();
    let mut serial = BigNum::new()?;
    serial.rand(128, MsbOption::ONE, false)?;
    let serial = Asn1Integer::from_bn(&serial)?;
    let mut identity = X509::builder()?;
    identity.set_version(2)?;
    identity.set_serial_number(&serial)?;
    identity.set_subject_name(&name)?;
    identity.set_issuer_name(&name)?;
    identity.set_pubkey(&key)?;
    let now = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)?
        .as_secs() as i64;
    let start = Asn1Time::from_unix(now - 300)?;
    let end = Asn1Time::from_unix(now + 86_400)?;
    identity.set_not_before(&start)?;
    identity.set_not_after(&end)?;
    let alternate_name = SubjectAlternativeName::new()
        .dns("localhost")
        .build(&identity.x509v3_context(None, None))?;
    identity.append_extension(alternate_name)?;
    identity.sign(&key, MessageDigest::sha256())?;
    let identity = identity.build();
    let mut acceptor = SslAcceptor::mozilla_intermediate_v5(SslMethod::tls_server())?;
    acceptor.set_certificate(&identity)?;
    acceptor.set_private_key(&key)?;
    let host_der = host.to_der()?;
    acceptor.cert_store_mut().add_cert(host)?;
    acceptor.set_verify_callback(
        SslVerifyMode::PEER | SslVerifyMode::FAIL_IF_NO_PEER_CERT,
        move |valid, chain| {
            valid
                && (chain.error_depth() != 0
                    || chain
                        .current_cert()
                        .and_then(|cert| cert.to_der().ok())
                        .as_ref()
                        == Some(&host_der))
        },
    );
    acceptor.set_alpn_select_callback(|_, offered| {
        openssl::ssl::select_next_proto(b"\x02h2", offered)
            .ok_or(openssl::ssl::AlpnError::ALERT_FATAL)
    });
    Ok((acceptor.build(), identity))
}

struct TlsStream(SslStream<TcpStream>);

impl Connected for TlsStream {
    type ConnectInfo = ();
    fn connect_info(&self) -> Self::ConnectInfo {}
}
impl AsyncRead for TlsStream {
    fn poll_read(
        mut self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &mut ReadBuf<'_>,
    ) -> Poll<io::Result<()>> {
        Pin::new(&mut self.0).poll_read(cx, buf)
    }
}
impl AsyncWrite for TlsStream {
    fn poll_write(
        mut self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &[u8],
    ) -> Poll<io::Result<usize>> {
        Pin::new(&mut self.0).poll_write(cx, buf)
    }
    fn poll_flush(mut self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<io::Result<()>> {
        Pin::new(&mut self.0).poll_flush(cx)
    }
    fn poll_shutdown(mut self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<io::Result<()>> {
        Pin::new(&mut self.0).poll_shutdown(cx)
    }
}

struct Health;

#[tonic::async_trait]
impl health_server::Health for Health {
    async fn check(
        &self,
        _: Request<HealthCheckRequest>,
    ) -> Result<Response<HealthCheckResponse>, Status> {
        Ok(Response::new(health_response()))
    }

    async fn watch(
        &self,
        _: Request<HealthCheckRequest>,
    ) -> Result<Response<tonic::codegen::BoxStream<HealthCheckResponse>>, Status> {
        Ok(Response::new(Box::pin(tokio_stream::once(Ok(
            health_response(),
        )))))
    }
}

fn health_response() -> HealthCheckResponse {
    HealthCheckResponse {
        status: health_check_response::ServingStatus::Serving as i32,
    }
}

struct Controller(Arc<Notify>);

#[tonic::async_trait]
impl grpc_controller_server::GrpcController for Controller {
    async fn shutdown(&self, _: Request<Empty>) -> Result<Response<Empty>, Status> {
        let shutdown = Arc::clone(&self.0);
        tokio::spawn(async move {
            sleep(Duration::from_millis(100)).await;
            shutdown.notify_one();
        });
        Ok(Response::new(Empty {}))
    }
}

struct Broker;

#[tonic::async_trait]
impl grpc_broker_server::GrpcBroker for Broker {
    async fn start_stream(
        &self,
        _: Request<Streaming<ConnInfo>>,
    ) -> Result<Response<tonic::codegen::BoxStream<ConnInfo>>, Status> {
        Ok(Response::new(Box::pin(tokio_stream::empty())))
    }
}

struct Stdio;

#[tonic::async_trait]
impl grpc_stdio_server::GrpcStdio for Stdio {
    async fn stream_stdio(
        &self,
        _: Request<()>,
    ) -> Result<Response<tonic::codegen::BoxStream<StdioData>>, Status> {
        Ok(Response::new(Box::pin(tokio_stream::empty())))
    }
}
