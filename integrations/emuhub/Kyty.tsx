import { Channel, invoke } from "@tauri-apps/api/core";
import { useState } from "react";

type Game = { title: string; name: string; game: string };
type Report = {
  event: string; games?: Game[]; elapsedMs?: number; guestFlip?: boolean;
  ok?: boolean; message?: string; advice?: string; errors?: string[]; warnings?: string[];
  log?: string; exitCode?: number;
};

export function Kyty() {
  const [games, setGames] = useState<Game[]>([]);
  const [title, setTitle] = useState("");
  const [fullscreen, setFullscreen] = useState(true);
  const [busy, setBusy] = useState(false);
  const [status, setStatus] = useState("Load the local KyTy library to choose a game.");
  const [log, setLog] = useState("");

  async function run(operation: "library" | "check" | "launch") {
    setBusy(true);
    setLog("");
    setStatus(operation === "library" ? "Reading library…" : "Checking game files and GPU…");
    const events = new Channel<Report>();
    events.onmessage = (event) => {
      if (event.log) setLog(event.log);
      switch (event.event) {
        case "library": {
          const rows = (event.games || []).filter(g => g.title).sort((a,b) => a.name.localeCompare(b.name));
          setGames(rows);
          setTitle(rows[0]?.title || "");
          setStatus(rows.length ? `${rows.length} games` : "Scan your games in KyTy first.");
          break;
        }
        case "check":
          setStatus([event.ok ? "Launch checks passed." : "Launch blocked.", ...(event.errors || []),
            ...(event.warnings || [])].join(" "));
          break;
        case "started": setStatus("Emulator started"); break;
        case "progress":
          setStatus(`${event.guestFlip ? "Game frame received" : "Starting game"} · ${Math.floor((event.elapsedMs || 0)/1000)} s`);
          break;
        case "finished":
          setStatus(event.ok ? "Session ended" : event.advice || `Emulator exited with code ${event.exitCode}. Check the log.`);
          break;
        case "error": setStatus(event.message || "KyTy request failed."); break;
      }
    };
    try {
      await invoke("kyty_request", { operation, title, fullscreen, events });
    } catch (error) {
      setStatus(String(error));
    } finally {
      setBusy(false);
    }
  }
  return <div style={{padding:"16px 0", display:"grid", gap:12}}>
    <div style={{display:"flex", gap:12, alignItems:"center", flexWrap:"wrap"}}>
      <strong>PlayStation 5 · KyTy</strong>
      <button className="button secondary" disabled={busy} onClick={() => run("library")}>
        {games.length ? "Refresh library" : "Load library"}
      </button>
    </div>
    {!!games.length && <div style={{display:"flex", alignItems:"center", gap:10, flexWrap:"wrap"}}>
      <select aria-label="KyTy game" style={{maxWidth:"100%", width:280, padding:8, colorScheme:"dark"}}
          disabled={busy} value={title} onChange={e => {setTitle(e.target.value); setLog(""); setStatus("");}}>
        {games.map(g => <option key={g.game} value={g.title}>{g.name} · {g.title}</option>)}
      </select>
      <label><input type="checkbox" checked={fullscreen} disabled={busy}
        onChange={e => setFullscreen(e.target.checked)} /> Fullscreen</label>
      <button className="button secondary" disabled={busy} onClick={() => run("check")}>Check</button>
      <button className="button primary" disabled={busy} onClick={() => run("launch")}>Play</button>
    </div>}
    <span role="status">{status}</span>
    {log && <small style={{overflowWrap:"anywhere", userSelect:"text"}}>{log}</small>}
  </div>;
}
