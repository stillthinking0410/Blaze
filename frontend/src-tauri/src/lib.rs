use std::{
    io::{Read, Write},
    net::{SocketAddr, TcpStream},
    sync::{
        Arc, Mutex,
        atomic::{AtomicBool, Ordering},
        mpsc::{self, Receiver, TryRecvError},
    },
    thread,
    time::{Duration, Instant},
};

use tauri::{Manager, RunEvent};
use tauri_plugin_shell::{
    ShellExt,
    process::{CommandChild, CommandEvent, TerminatedPayload},
};

struct BackendProcess {
    _child: CommandChild,
    exited: Mutex<Receiver<TerminatedPayload>>,
    shutdown_started: AtomicBool,
    shutdown_complete: AtomicBool,
}

fn request_backend_shutdown() -> std::io::Result<()> {
    let address = SocketAddr::from(([127, 0, 0, 1], 8080));
    let mut stream = TcpStream::connect_timeout(&address, Duration::from_secs(1))?;
    stream.set_read_timeout(Some(Duration::from_secs(2)))?;
    stream.write_all(
        b"POST /api/shutdown HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\nContent-Length: 0\r\n\r\n",
    )?;

    let mut response = Vec::new();
    stream.read_to_end(&mut response)?;
    if !response.starts_with(b"HTTP/1.1 202") {
        return Err(std::io::Error::other(format!(
            "Unexpected backend shutdown response: {}",
            String::from_utf8_lossy(&response)
        )));
    }

    Ok(())
}

fn stop_backend(backend: &BackendProcess) -> Result<(), String> {
    let shutdown_deadline = Instant::now() + Duration::from_secs(10);

    loop {
        let exit_status = backend
            .exited
            .lock()
            .map_err(|error| format!("Failed to lock backend exit receiver: {error}"))?
            .try_recv();
        match exit_status {
            Ok(status) => {
                log_backend_exit(&status);
                return Ok(());
            }
            Err(TryRecvError::Disconnected) => {
                return Err("Backend exit monitor disconnected".to_string());
            }
            Err(TryRecvError::Empty) => {}
        }

        match request_backend_shutdown() {
            Ok(()) => break,
            Err(error) if Instant::now() < shutdown_deadline => {
                log::info!("Backend is not ready to shut down yet: {error}");
                thread::sleep(Duration::from_millis(100));
            }
            Err(error) => {
                return Err(format!("Could not request backend shutdown: {error}"));
            }
        }
    }

    loop {
        let exit_status = backend
            .exited
            .lock()
            .map_err(|error| format!("Failed to lock backend exit receiver: {error}"))?
            .recv_timeout(Duration::from_secs(30));
        match exit_status {
            Ok(status) => {
                log_backend_exit(&status);
                return Ok(());
            }
            Err(mpsc::RecvTimeoutError::Timeout) => {
                log::warn!("Still waiting for the backend to shut down safely");
            }
            Err(mpsc::RecvTimeoutError::Disconnected) => {
                return Err("Backend exit monitor disconnected".to_string());
            }
        }
    }
}

fn log_backend_exit(status: &TerminatedPayload) {
    if status.code == Some(0) && status.signal.is_none() {
        log::info!("Blaze backend exited cleanly");
    } else {
        log::warn!(
            "Blaze backend exited with code {:?} and signal {:?}",
            status.code,
            status.signal
        );
    }
}

#[cfg_attr(mobile, tauri::mobile_entry_point)]
pub fn run() {
    let app = tauri::Builder::default()
        .plugin(tauri_plugin_shell::init())
        .setup(|app| {
            if cfg!(debug_assertions) {
                app.handle().plugin(
                    tauri_plugin_log::Builder::default()
                        .level(log::LevelFilter::Info)
                        .build(),
                )?;
            }

            let app_data_dir = app.path().app_data_dir()?;
            std::fs::create_dir_all(&app_data_dir)?;

            let command = app
                .shell()
                .sidecar("blaze")?
                .args(["--data-dir"])
                .arg(app_data_dir.as_os_str());

            #[cfg(all(target_os = "macos", not(debug_assertions)))]
            let command = {
                let exiftool_dir = app.path().resource_dir()?.join("exiftool");
                let launcher = exiftool_dir.join("exiftool");
                if !launcher.is_file() || !std::path::Path::new("/usr/bin/perl").is_file() {
                    return Err(std::io::Error::other(format!(
                        "Bundled ExifTool or system Perl is unavailable: {}",
                        launcher.display()
                    ))
                    .into());
                }

                let version = std::process::Command::new(&launcher)
                    .args(["-config", "", "-ver"])
                    .output()?;
                if !version.status.success() || version.stdout.is_empty() {
                    return Err(std::io::Error::other(format!(
                        "Bundled ExifTool failed its startup check: {}",
                        String::from_utf8_lossy(&version.stderr).trim()
                    ))
                    .into());
                }

                let mut paths = vec![exiftool_dir];
                if let Some(path) = std::env::var_os("PATH") {
                    paths.extend(std::env::split_paths(&path));
                }
                command.env("PATH", std::env::join_paths(paths)?)
            };

            let (mut events, child) = command.spawn()?;
            let (exit_sender, exit_receiver) = mpsc::channel();
            tauri::async_runtime::spawn(async move {
                while let Some(event) = events.recv().await {
                    match event {
                        CommandEvent::Stdout(line) => {
                            log::info!("Blaze backend: {}", String::from_utf8_lossy(&line).trim());
                        }
                        CommandEvent::Stderr(line) => {
                            log::error!("Blaze backend: {}", String::from_utf8_lossy(&line).trim());
                        }
                        CommandEvent::Error(error) => {
                            log::error!("Blaze backend process error: {error}");
                        }
                        CommandEvent::Terminated(status) => {
                            log_backend_exit(&status);
                            let _ = exit_sender.send(status);
                            break;
                        }
                        _ => {}
                    }
                }
            });

            app.manage(Arc::new(BackendProcess {
                _child: child,
                exited: Mutex::new(exit_receiver),
                shutdown_started: AtomicBool::new(false),
                shutdown_complete: AtomicBool::new(false),
            }));

            Ok(())
        })
        .build(tauri::generate_context!())
        .expect("error while building tauri application");

    app.run(|app_handle, event| {
        let RunEvent::ExitRequested { api, .. } = event else {
            return;
        };

        let backend = app_handle.state::<Arc<BackendProcess>>().inner().clone();
        if backend.shutdown_complete.load(Ordering::Acquire) {
            return;
        }

        api.prevent_exit();
        if backend.shutdown_started.swap(true, Ordering::AcqRel) {
            return;
        }

        let app_handle = app_handle.clone();
        let thread_backend = backend.clone();
        if let Err(error) = thread::Builder::new()
            .name("blaze-backend-shutdown".to_string())
            .spawn(move || match stop_backend(&thread_backend) {
                Ok(()) => {
                    thread_backend
                        .shutdown_complete
                        .store(true, Ordering::Release);
                    app_handle.exit(0);
                }
                Err(error) => {
                    log::error!("Failed to shut down Blaze backend: {error}");
                    thread_backend
                        .shutdown_started
                        .store(false, Ordering::Release);
                }
            })
        {
            log::error!("Failed to start backend shutdown thread: {error}");
            backend.shutdown_started.store(false, Ordering::Release);
        }
    });
}
