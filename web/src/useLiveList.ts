import { useCallback, useEffect, useRef, useState, type Dispatch, type SetStateAction } from "react";
import { describeError, isUnauthorized } from "./api";
import type { HubNotification } from "./types";

export type NotificationSubscriber = (
  listener: (notification: HubNotification) => void,
) => () => void;

interface LiveListOptions<T> {
  load: (signal?: AbortSignal) => Promise<T[]>;
  notificationTypes: string[];
  subscribeNotifications: NotificationSubscriber;
  reconnectTick: number;
  onUnauthorized: () => void;
}

export interface LiveListResult<T> {
  items: T[];
  setItems: Dispatch<SetStateAction<T[]>>;
  loading: boolean;
  error: string | null;
  refresh: (silent?: boolean) => Promise<void>;
}

export function useLiveList<T>({
  load,
  notificationTypes,
  subscribeNotifications,
  reconnectTick,
  onUnauthorized,
}: LiveListOptions<T>): LiveListResult<T> {
  const [items, setItems] = useState<T[]>([]);
  const [loading, setLoading] = useState(true);
  const [error, setError] = useState<string | null>(null);
  const loadRef = useRef(load);
  loadRef.current = load;
  const unauthorizedRef = useRef(onUnauthorized);
  unauthorizedRef.current = onUnauthorized;
  const notificationTypesRef = useRef(notificationTypes);
  notificationTypesRef.current = notificationTypes;
  const sequenceRef = useRef(0);
  const controllerRef = useRef<AbortController | null>(null);

  const refresh = useCallback(async (silent = false) => {
    controllerRef.current?.abort();
    const controller = new AbortController();
    controllerRef.current = controller;
    const sequence = ++sequenceRef.current;
    if (!silent) {
      setLoading(true);
    }
    try {
      const list = await loadRef.current(controller.signal);
      if (controller.signal.aborted || sequence !== sequenceRef.current) {
        return;
      }
      setItems(list);
      setError(null);
    } catch (loadError) {
      if (controller.signal.aborted || sequence !== sequenceRef.current) {
        return;
      }
      if (isUnauthorized(loadError)) {
        unauthorizedRef.current();
        return;
      }
      setError(describeError(loadError));
    } finally {
      if (sequence === sequenceRef.current && !silent) {
        setLoading(false);
      }
    }
  }, []);

  useEffect(() => {
    void refresh();
    return () => {
      controllerRef.current?.abort();
      sequenceRef.current += 1;
    };
  }, [refresh]);

  useEffect(() => {
    if (reconnectTick === 0) {
      return;
    }
    void refresh(true);
  }, [reconnectTick, refresh]);

  useEffect(() => {
    let timer: number | undefined;
    const unsubscribe = subscribeNotifications((notification) => {
      if (!notificationTypesRef.current.includes(notification.type)) {
        return;
      }
      if (timer !== undefined) {
        window.clearTimeout(timer);
      }
      timer = window.setTimeout(() => {
        timer = undefined;
        void refresh(true);
      }, 150);
    });
    return () => {
      unsubscribe();
      if (timer !== undefined) {
        window.clearTimeout(timer);
      }
    };
  }, [subscribeNotifications, refresh]);

  return { items, setItems, loading, error, refresh };
}
