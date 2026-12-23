import { useEffect, useRef, useState } from "react";
import type { HubNotification } from "./types";

export type SocketStatus = "disconnected" | "connecting" | "live";

export function useHubSocket(
  enabled: boolean,
  onNotification: (notification: HubNotification) => void,
  onConnected: () => void,
): SocketStatus {
  const [status, setStatus] = useState<SocketStatus>("disconnected");
  const notificationRef = useRef(onNotification);
  const connectedRef = useRef(onConnected);
  notificationRef.current = onNotification;
  connectedRef.current = onConnected;

  useEffect(() => {
    if (!enabled) {
      setStatus("disconnected");
      return;
    }

    let stopped = false;
    let socket: WebSocket | null = null;
    let reconnectTimer: number | undefined;
    let reconnectDelay = 1000;

    const connect = () => {
      if (stopped) {
        return;
      }
      setStatus("connecting");
      const scheme = window.location.protocol === "https:" ? "wss://" : "ws://";
      const nextSocket = new WebSocket(`${scheme}${window.location.host}/ws/ui`);
      socket = nextSocket;

      nextSocket.onopen = () => {
        if (stopped) {
          nextSocket.close();
          return;
        }
        reconnectDelay = 1000;
        setStatus("live");
        connectedRef.current();
      };

      nextSocket.onmessage = (event) => {
        try {
          const parsed: unknown = JSON.parse(String(event.data));
          if (isRecord(parsed) && typeof parsed.type === "string") {
            notificationRef.current(parsed as unknown as HubNotification);
          }
        } catch {
          // Ignore malformed notifications; the next snapshot refresh recovers state.
        }
      };

      nextSocket.onclose = () => {
        if (stopped) {
          return;
        }
        setStatus("disconnected");
        reconnectTimer = window.setTimeout(() => {
          reconnectDelay = Math.min(reconnectDelay * 2, 15000);
          connect();
        }, reconnectDelay);
      };

      nextSocket.onerror = () => {
        nextSocket.close();
      };
    };

    connect();

    return () => {
      stopped = true;
      if (reconnectTimer !== undefined) {
        window.clearTimeout(reconnectTimer);
      }
      if (socket !== null) {
        socket.onclose = null;
        socket.onopen = null;
        socket.onmessage = null;
        socket.onerror = null;
        socket.close();
      }
      setStatus("disconnected");
    };
  }, [enabled]);

  return status;
}

function isRecord(value: unknown): value is Record<string, unknown> {
  return typeof value === "object" && value !== null && !Array.isArray(value);
}
