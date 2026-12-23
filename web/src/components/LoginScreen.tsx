import { useState, type FormEvent } from "react";
import { describeError, login } from "../api";
import { Spinner } from "./Spinner";

export function LoginScreen({
  onLogin,
  notice,
}: {
  onLogin: () => void | Promise<void>;
  notice?: string | null;
}) {
  const [token, setToken] = useState("");
  const [error, setError] = useState<string | null>(null);
  const [submitting, setSubmitting] = useState(false);

  const handleSubmit = async (event: FormEvent<HTMLFormElement>) => {
    event.preventDefault();
    const trimmed = token.trim();
    if (trimmed.length === 0) {
      setError("Enter the operator token.");
      return;
    }
    setSubmitting(true);
    setError(null);
    try {
      await login(trimmed);
      setToken("");
      await onLogin();
    } catch (loginError) {
      setError(describeError(loginError));
    } finally {
      setSubmitting(false);
    }
  };

  return (
    <div className="flex min-h-screen items-center justify-center bg-slate-950 px-4 py-10">
      <div className="w-full max-w-sm rounded-2xl border border-slate-800 bg-slate-900/80 p-6 shadow-2xl shadow-black/40">
        <div className="mb-6 flex items-center gap-3">
          <div className="flex h-10 w-10 items-center justify-center rounded-xl border border-indigo-400/30 bg-indigo-500/15 text-sm font-semibold text-indigo-200">
            AH
          </div>
          <div>
            <h1 className="text-base font-semibold text-slate-100">Agent Hub</h1>
            <p className="text-xs text-slate-400">Operator console</p>
          </div>
        </div>

        <form onSubmit={handleSubmit} className="space-y-4">
          <div>
            <label htmlFor="token-input" className="mb-1.5 block text-xs font-medium text-slate-300">
              Operator token
            </label>
            <input
              id="token-input"
              type="password"
              value={token}
              onChange={(event) => setToken(event.target.value)}
              autoComplete="current-password"
              autoFocus
              className="w-full rounded-lg border border-slate-700 bg-slate-950 px-3 py-2 text-sm text-slate-100 outline-none transition focus:border-indigo-400 focus:ring-2 focus:ring-indigo-500/20"
              placeholder="Paste your hub token"
            />
          </div>
          {error !== null && (
            <div className="rounded-lg border border-rose-500/30 bg-rose-500/10 px-3 py-2 text-xs text-rose-200">
              {error}
            </div>
          )}
          {error === null && notice ? (
            <div className="rounded-lg border border-amber-500/30 bg-amber-500/10 px-3 py-2 text-xs text-amber-200">
              {notice}
            </div>
          ) : null}
          <button
            type="submit"
            disabled={submitting}
            className="flex w-full items-center justify-center gap-2 rounded-lg bg-indigo-500 px-3 py-2 text-sm font-medium text-white transition hover:bg-indigo-400 disabled:cursor-not-allowed disabled:opacity-60"
          >
            {submitting ? <Spinner className="h-4 w-4" /> : null}
            Sign in
          </button>
        </form>

        <p className="mt-5 text-[11px] leading-relaxed text-slate-500">
          The token is exchanged for an HttpOnly session cookie. The hub only listens on loopback or Tailscale.
        </p>
      </div>
    </div>
  );
}
