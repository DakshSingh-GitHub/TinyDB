import { NextResponse } from "next/server";
import {
  buildDbUserListFrame,
  buildDbUserSwitchFrame,
  buildDbUserUpsertFrame,
} from "@/lib/tinydb-wire";
import { isHostedBuiltInTarget } from "@/lib/device-auth";
import { verifyGoogleSessionFromRequest } from "@/lib/firebase-admin";
import { uploadUserDbToCloud } from "@/lib/cloud-storage";
import { resolveServerTarget, sendOnSession } from "@/lib/session-pool";

export const runtime = "nodejs";

export async function GET(req: Request) {
  const started = performance.now();
  try {
    const { response, wireBytes } = await sendOnSession(req, buildDbUserListFrame());
    const elapsedMs = Number((performance.now() - started).toFixed(2));

    if (response.type === "ERROR") {
      return NextResponse.json(
        { ok: false, error: response.message, errorCode: response.errorCode, elapsedMs },
        { status: 400 }
      );
    }
    if (response.type !== "DB_USERS") {
      return NextResponse.json(
        { ok: false, error: "Unexpected response to DB_USER_LIST", elapsedMs },
        { status: 502 }
      );
    }

    let users: Array<{ username: string; role: string; allowedTables: string[] }> = [];
    try {
      users = JSON.parse(response.usersJson);
    } catch {
      users = [];
    }

    return NextResponse.json({ ok: true, users, elapsedMs, wireBytes });
  } catch (err) {
    const elapsedMs = Number((performance.now() - started).toFixed(2));
    return NextResponse.json(
      {
        ok: false,
        error: err instanceof Error ? err.message : "Failed to list database users",
        elapsedMs,
      },
      { status: 503 }
    );
  }
}

export async function POST(req: Request) {
  const started = performance.now();
  try {
    const body = (await req.json()) as {
      username?: string;
      password?: string;
      role?: string;
      allowedTables?: string;
    };

    const username = (body.username ?? "").trim();
    const password = body.password ?? "";
    const role = (body.role ?? "editor").trim().toLowerCase();
    const allowedTables = (body.allowedTables ?? "").trim();

    if (!username || !password) {
      return NextResponse.json(
        { ok: false, error: "Username and password are required." },
        { status: 400 }
      );
    }

    const { response, wireBytes, session } = await sendOnSession(
      req,
      buildDbUserUpsertFrame(username, password, role, allowedTables)
    );
    const elapsedMs = Number((performance.now() - started).toFixed(2));

    if (response.type === "ERROR") {
      return NextResponse.json(
        { ok: false, error: response.message, errorCode: response.errorCode, elapsedMs },
        { status: 400 }
      );
    }
    if (response.type !== "UPDATE_OK") {
      return NextResponse.json(
        { ok: false, error: "Unexpected response to DB_USER_UPSERT", elapsedMs },
        { status: 502 }
      );
    }

    const target = resolveServerTarget(req);
    if (isHostedBuiltInTarget(target.host, target.port) && session.activeDb) {
      const uid = session.uid || (await verifyGoogleSessionFromRequest(req))?.uid;
      if (uid) {
        session.uid = uid;
        await uploadUserDbToCloud(uid, session.activeDb);
      }
    }

    return NextResponse.json({
      ok: true,
      username,
      role,
      message: response.message || `Created database user '${username}' (${role})`,
      elapsedMs,
      wireBytes,
    });
  } catch (err) {
    const elapsedMs = Number((performance.now() - started).toFixed(2));
    return NextResponse.json(
      {
        ok: false,
        error: err instanceof Error ? err.message : "Failed to create database user",
        elapsedMs,
      },
      { status: 503 }
    );
  }
}

export async function PUT(req: Request) {
  const started = performance.now();
  try {
    const body = (await req.json()) as {
      username?: string;
      password?: string;
      resetToParent?: boolean;
      parentRole?: string;
    };

    const username = (body.username ?? "").trim();
    const password = body.password ?? "";
    const resetToParent = Boolean(body.resetToParent);

    if (!username) {
      return NextResponse.json(
        { ok: false, error: "Username is required." },
        { status: 400 }
      );
    }
    if (!resetToParent && !password) {
      return NextResponse.json(
        { ok: false, error: "Password is required." },
        { status: 400 }
      );
    }

    // Never trust client-supplied parentRole; derive server-side from verified session/auth.
    let resolvedParentRole = "";
    if (resetToParent) {
      const target = resolveServerTarget(req);
      if (isHostedBuiltInTarget(target.host, target.port)) {
        const googleUser = await verifyGoogleSessionFromRequest(req);
        if (!googleUser) {
          return NextResponse.json(
            { ok: false, error: "Google authentication required to reset to owner session." },
            { status: 401 }
          );
        }
        resolvedParentRole = "parent_superuser";
      }
    }

    const { response, wireBytes } = await sendOnSession(
      req,
      buildDbUserSwitchFrame(username, password, resetToParent, resolvedParentRole)
    );
    const elapsedMs = Number((performance.now() - started).toFixed(2));

    if (response.type === "ERROR") {
      return NextResponse.json(
        { ok: false, error: response.message, errorCode: response.errorCode, elapsedMs },
        { status: 401 }
      );
    }
    if (response.type !== "AUTH_OK") {
      return NextResponse.json(
        { ok: false, error: "Unexpected response to DB_USER_SWITCH", elapsedMs },
        { status: 502 }
      );
    }

    return NextResponse.json({
      ok: true,
      username,
      role: response.role,
      resetToParent,
      elapsedMs,
      wireBytes,
    });
  } catch (err) {
    const elapsedMs = Number((performance.now() - started).toFixed(2));
    return NextResponse.json(
      {
        ok: false,
        error: err instanceof Error ? err.message : "Failed to switch database user",
        elapsedMs,
      },
      { status: 503 }
    );
  }
}
