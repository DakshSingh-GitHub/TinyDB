import type { Metadata } from 'next';
import { IBM_Plex_Sans, JetBrains_Mono } from 'next/font/google';
import './globals.css';

const ibmPlexSans = IBM_Plex_Sans({
  variable: '--font-sans',
  subsets: ['latin'],
  weight: ['400', '500', '600'],
});

const jetbrainsMono = JetBrains_Mono({
  variable: '--font-mono',
  subsets: ['latin'],
  weight: ['400', '500', '600'],
});

export const metadata: Metadata = {
  title: 'TINYDB // STUDIO — Database Workbench & Wire Protocol Inspector',
  description:
    'Technical systems workbench for TinyDB C++23 engine and TinyDB-Net Project Loom TCP server.',
};

export default function RootLayout({
  children,
}: Readonly<{
  children: React.ReactNode;
}>) {
  return (
    <html
      lang="en"
      className={`${ibmPlexSans.variable} ${jetbrainsMono.variable} h-full antialiased`}
    >
      <body className="min-h-full bg-[#0D0E10] text-[#E6E8EB] font-sans selection:bg-[#262A30] selection:text-[#E6E8EB]">
        {children}
      </body>
    </html>
  );
}
