fn main() -> Result<(), Box<dyn std::error::Error>> {
    let directory = "../proto";
    let paths = [
        "provider.proto",
        "grpc_broker.proto",
        "grpc_controller.proto",
        "grpc_stdio.proto",
        "health.proto",
    ]
    .map(|name| format!("{directory}/{name}"));
    tonic_prost_build::configure()
        .build_client(false)
        .generate_default_stubs(true)
        .compile_protos(&paths, &[directory.to_owned()])?;
    Ok(())
}
