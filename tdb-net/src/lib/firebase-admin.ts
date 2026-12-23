import { getApps, initializeApp, applicationDefault, type App } from "firebase-admin/app";
import { getAuth } from "firebase-admin/auth";
import { getStorage } from "firebase-admin/storage";

export const SESSION_COOKIE_NAME = "__session";
const SESSION_COOKIE_MAX_AGE_MS = 14 * 24 * 60 * 60 * 1000; // 14 days
const DEFAULT_PROJECT_ID = process.env.FIREBASE_PROJECT_ID || "vlyxir-96a0b";
const DEFAULT_STORAGE_BUCKET =
  process.env.TINYDB_STORAGE_BUCKET || "vlyxir-96a0b.firebasestorage.app";

export interface VerifiedGoogleUser {
  uid: string;
  email?: string;
  name?: string;
  picture?: string;
}

function getAdminApp(): App {
  if (getApps().length > 0) {
    return getApps()[0]!;
  }
  return initializeApp({
    credential: applicationDefault(),
    projectId: DEFAULT_PROJECT_ID,
    storageBucket: DEFAULT_STORAGE_BUCKET,
  });
}

export function getAdminAuth() {
  return getAuth(getAdminApp());
}

export function getAdminBucket() {
  return getStorage(getAdminApp()).bucket(DEFAULT_STORAGE_BUCKET);
}

export function parseCookieValue(cookieHeader: string | null, name: string): string | null {
  if (!cookieHeader) return null;
  const parts = cookieHeader.split(";");
  for (const part of parts) {
    const idx = part.indexOf("=");
    if (idx < 0) continue;
    const key = part.slice(0, idx).trim();
    if (key === name) {
      const val = part.slice(idx + 1).trim();
      try {
        return decodeURIComponent(val);
      } catch {
        return val;
      }
    }
  }
  return null;
}

export async function verifyGoogleIdToken(idToken: string): Promise<VerifiedGoogleUser> {
  const decoded = await getAdminAuth().verifyIdToken(idToken, false);
  return {
    uid: decoded.uid,
    email: decoded.email,
    name: typeof decoded.name === "string" ? decoded.name : undefined,
    picture: typeof decoded.picture === "string" ? decoded.picture : undefined,
  };
}

export async function createGoogleSessionCookie(idToken: string): Promise<{
  cookieValue: string;
  maxAgeSeconds: number;
}> {
  const cookieValue = await getAdminAuth().createSessionCookie(idToken, {
    expiresIn: SESSION_COOKIE_MAX_AGE_MS,
  });
  return {
    cookieValue,
    maxAgeSeconds: Math.floor(SESSION_COOKIE_MAX_AGE_MS / 1000),
  };
}

export async function verifyGoogleSessionFromRequest(
  req: Request
): Promise<VerifiedGoogleUser | null> {
  const sessionCookie = parseCookieValue(req.headers.get("cookie"), SESSION_COOKIE_NAME);
  if (sessionCookie) {
    try {
      const decoded = await getAdminAuth().verifySessionCookie(sessionCookie, false);
      return {
        uid: decoded.uid,
        email: decoded.email,
        name: typeof decoded.name === "string" ? decoded.name : undefined,
        picture: typeof decoded.picture === "string" ? decoded.picture : undefined,
      };
    } catch {
      // Cookie expired or invalid — fall through to Bearer check.
    }
  }

  const authHeader = req.headers.get("authorization") || "";
  if (authHeader.toLowerCase().startsWith("bearer ")) {
    const token = authHeader.slice(7).trim();
    if (token) {
      try {
        return await verifyGoogleIdToken(token);
      } catch {
        return null;
      }
    }
  }

  return null;
}

export function buildSessionCookieHeader(cookieValue: string, maxAgeSeconds: number): string {
  const isProd = process.env.NODE_ENV === "production";
  const attrs = [
    `${SESSION_COOKIE_NAME}=${encodeURIComponent(cookieValue)}`,
    `Max-Age=${maxAgeSeconds}`,
    "Path=/",
    "HttpOnly",
    "SameSite=Lax",
  ];
  if (isProd) {
    attrs.push("Secure");
  }
  return attrs.join("; ");
}

export function buildClearSessionCookieHeader(): string {
  const isProd = process.env.NODE_ENV === "production";
  const attrs = [
    `${SESSION_COOKIE_NAME}=`,
    "Max-Age=0",
    "Path=/",
    "HttpOnly",
    "SameSite=Lax",
  ];
  if (isProd) {
    attrs.push("Secure");
  }
  return attrs.join("; ");
}
