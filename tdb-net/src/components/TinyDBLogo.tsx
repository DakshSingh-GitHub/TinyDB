"use client";

import React from "react";

interface TinyDBLogoProps {
  size?: number;
  className?: string;
}

export function TinyDBLogo({ size = 20, className = "" }: TinyDBLogoProps) {
  return (
    <img
      src="/logo.png"
      alt="TinyDB logo"
      width={size}
      height={size}
      decoding="async"
      className={`shrink-0 rounded-[5px] object-cover select-none ${className}`}
      style={{ width: size, height: size }}
    />
  );
}
