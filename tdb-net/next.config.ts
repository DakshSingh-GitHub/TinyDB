import type { NextConfig } from "next";

const nextConfig: NextConfig = {
  reactStrictMode: true,
  output: "standalone",
  serverExternalPackages: ["firebase-admin", "@google-cloud/storage"],
  outputFileTracingIncludes: {
    "/api/**": [
      "./node_modules/lru-cache/**/*",
      "./node_modules/firebase-admin/**/*",
      "./node_modules/@google-cloud/**/*",
    ],
  },
  async headers() {
    return [
      {
        source: "/:path((?!_next/static|_next/image|favicon.ico).*)",
        headers: [
          {
            key: "Cache-Control",
            value: "no-cache, no-store, must-revalidate",
          },
        ],
      },
    ];
  },
};

export default nextConfig;
