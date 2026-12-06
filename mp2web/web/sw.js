// Makes the page installable as an app. It caches nothing and does not touch requests, so every
// request still goes to the server with its isolation headers, and the game files stay in browser storage.
self.addEventListener('install', () => self.skipWaiting());
self.addEventListener('activate', e => e.waitUntil(self.clients.claim()));
