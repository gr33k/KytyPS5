use serde_json::{json, Value};
use std::io::{BufRead, BufReader, Write};
use std::process::{Command, Stdio};
use tauri::{ipc::Channel, WebviewWindow};

fn exchange(request: Value, mut emit: impl FnMut(Value)) -> Result<(), String> {
    let hub = match std::env::var_os("KYTY_HUB") {
        Some(path) => std::path::PathBuf::from(path),
        None => std::env::current_exe().map_err(|e| e.to_string())?.with_file_name("kyty_hub.exe"),
    };
    if !hub.is_absolute() || !hub.is_file() {
        return Err("Set KYTY_HUB to the full path of kyty_hub.exe and reopen EmuHub.".into());
    }
    let mut command = Command::new(hub);
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        command.creation_flags(0x08000000); // CREATE_NO_WINDOW
    }
    let mut child = command.stdin(Stdio::piped()).stdout(Stdio::piped()).spawn()
        .map_err(|e| format!("Cannot start KyTy: {e}"))?;
    let stream = (|| -> Result<bool, String> {
        writeln!(child.stdin.take().unwrap(), "{request}").map_err(|e| e.to_string())?;
        let mut terminal = false;
        for line in BufReader::new(child.stdout.take().unwrap()).lines() {
            let event: Value = serde_json::from_str(&line.map_err(|e| e.to_string())?)
                .map_err(|e| format!("Invalid KyTy response: {e}"))?;
            if event["v"] != 1 || event["id"] != request["id"] {
                return Err("Unexpected KyTy response version or request ID".into());
            }
            terminal = matches!(event["event"].as_str(), Some("finished" | "library" | "error"))
                || (event["event"] == "check" && (request["command"] == "check" || event["ok"] == false));
            emit(event);
        }
        Ok(terminal)
    })();
    let status = child.wait().map_err(|e| e.to_string())?;
    if !stream? {
        return Err(format!("KyTy ended without a result ({status})"));
    }
    Ok(())
}

#[tauri::command]
pub async fn kyty_request(window: WebviewWindow, operation: String, title: String,
                          fullscreen: bool, events: Channel<Value>) -> Result<(), String> {
    if window.label() != "desktop-settings" {
        return Err("Local settings window required".into());
    }
    let mut request = json!({"v":1, "id":"emuhub-desktop", "command":operation});
    match operation.as_str() {
        "library" => (),
        "check" | "launch" if !title.is_empty() && title.len() <= 32 => {
            request["title"] = json!(title);
            request["fullscreen"] = json!(fullscreen);
        }
        _ => return Err("Choose a game from the local library".into()),
    }
    tauri::async_runtime::spawn_blocking(move || exchange(request, |event| {
        // Always drain the pipe, even if the settings window has closed.
        let _ = events.send(event);
    })).await.map_err(|e| e.to_string())?
}
