mod provider;
mod transport;

pub mod protocol {
    tonic::include_proto!("ptah.provider.experimental");
}
pub mod plugin {
    tonic::include_proto!("plugin");
}
pub mod health {
    tonic::include_proto!("grpc.health.v1");
}

#[tokio::main]
async fn main() {
    if transport::serve().await.is_err() {
        eprintln!("The Rust provider could not start its authenticated transport.");
        std::process::exit(1);
    }
}
