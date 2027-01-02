/* @license This file Copyright © Mnemosaic LLC.
   It may be used under GPLv2 (SPDX: GPL-2.0-only), GPLv3 (SPDX: GPL-3.0-only),
   or any future license endorsed by Mnemosaic LLC.
   License text can be found in the licenses/ folder. */

import { Formatter } from './formatter.js';
import { Prefs } from './prefs.js';
import { setTextContent } from './utils.js';

// order used for the per-torrent summary
const known_peer_states = [
  'connecting',
  'waiting',
  'backoff',
  'idle',
  'banned',
  'blocked',
];

// filled = connected, half = connecting, hollow, dotted and small =
// not connected
const peer_state_icons = Object.freeze({
  backoff: '◌',
  banned: '⊘',
  blocked: '⊘',
  connected: '●',
  connecting: '◐',
  idle: '◦',
  waiting: '○',
});

// names for a peer's `from_first`
const peer_source_names = Object.freeze({
  dht: 'DHT',
  holepunch: 'Holepunch',
  incoming: 'Incoming',
  lpd: 'Local network',
  ltep: "Peer's own report",
  pex: 'Peer exchange',
  resume: 'Earlier session',
  tracker: 'Tracker',
});

// "192.168.2.21:40007", or "[2a01::1]:51611"
function addressAndPort({ address, port }) {
  return address.includes(':') ? `[${address}]:${port}` : `${address}:${port}`;
}

function peerStatusTitle(flag_string) {
  const texts = Object.seal({
    '?': "We unchoked this peer, but they're not interested",
    D: 'Downloading from this peer',
    E: 'Encrypted Connection',
    H: 'Peer was discovered through Distributed Hash Table (DHT)',
    I: 'Peer is an incoming connection',
    K: "Peer has unchoked us, but we're not interested",
    O: 'Optimistic unchoke',
    T: 'Peer is connected via uTP',
    U: 'Uploading to peer',
    X: 'Peer was discovered through Peer Exchange (PEX)',
    d: "We would download from this peer if they'd let us",
    h: 'Peer supports holepunch (BEP 55)',
    u: "We would upload to this peer if they'd ask",
  });

  return [...flag_string]
    .filter((ch) => texts[ch])
    .map((ch) => `${ch}: ${texts[ch]}`)
    .join('\n');
}

// connecting › banned › blocked › backoff › idle › waiting
export function knownPeerState(peer, now) {
  if (peer.is_connecting) {
    return 'connecting';
  }
  if (peer.is_banned) {
    return 'banned';
  }
  if (peer.is_blocklisted) {
    return 'blocked';
  }
  if (peer.next_attempt_time > now) {
    return 'backoff';
  }
  if (peer.is_inactive) {
    return 'idle';
  }
  return 'waiting';
}

// Explains a not-connected peer's state in full for its status tooltip
function knownPeerTooltip({ now, peer, state, tor }) {
  const lines = [];
  // a stopped, queued or checking torrent connects to nobody
  const is_running = tor.isDownloading() || tor.isSeeding();
  switch (state) {
    case 'connecting':
      lines.push('Connecting', 'Handshake in progress.');
      break;
    case 'banned':
      lines.push('Banned', 'This peer sent corrupt data.');
      break;
    case 'blocked':
      lines.push('Blocked', 'This address is on a blocklist.');
      break;
    case 'backoff': {
      lines.push('Backoff');
      if (peer.is_connectable === false) {
        lines.push('The peer could not be reached.');
      }
      if (peer.fruitless_count > 0) {
        lines.push(
          Formatter.countString(
            'connection attempt exchanged no data.',
            'connection attempts in a row exchanged no data.',
            peer.fruitless_count,
          ),
        );
      }
      if (lines.length === 1) {
        lines.push('Recently disconnected.');
      }
      if (is_running) {
        const wait = Formatter.timeInterval(peer.next_attempt_time - now, 2);
        lines.push(`Next attempt in ${wait}.`);
      } else {
        lines.push('The torrent is not running.');
      }
      break;
    }
    case 'idle': {
      lines.push('Idle');
      if (peer.connection_changed_time > 0) {
        const since = Formatter.timeInterval(
          now - peer.connection_changed_time,
          2,
        );
        lines.push(`No connection activity for ${since}.`);
      }
      lines.push('Dropped first when the list of known peers is trimmed.');
      break;
    }
    default:
      lines.push('Waiting');
      if (!is_running) {
        lines.push('The torrent is not running.');
      } else if ((peer.is_upload_only || peer.is_seed) && tor.isDone()) {
        lines.push('Neither side needs data, so there is nothing to exchange.');
      } else {
        lines.push('Can connect as soon as a connection slot is free.');
      }
  }
  const source = peer_source_names[peer.from_first];
  if (source) {
    lines.push(`First found via: ${source}.`);
  }
  return lines.join('\n');
}

function peerStateIcon(state) {
  const icon = document.createElement('span');
  icon.classList.add('peer-state-icon');
  setTextContent(icon, peer_state_icons[state]);
  return icon;
}

// e.g. "50 ● connected · 195 not connected: 122 ◐ connecting · 73 ○ waiting";
// the icons make it the legend for the Status column
export function peerSummary(tor, now) {
  const connected = [
    `${tor.getPeers().length} `,
    peerStateIcon('connected'),
    ' connected',
  ];
  if (!tor.hasKnownPeers()) {
    return connected;
  }

  const known = tor.getNotConnectedPeers();
  const states = known.map((peer) => knownPeerState(peer, now));
  const counts = known_peer_states
    .map((state) => [state, states.filter((s) => s === state).length])
    .filter(([, n]) => n > 0);

  const parts = [...connected, ` · ${known.length} not connected`];
  for (const [index, [state, n]] of counts.entries()) {
    parts.push(
      index === 0 ? ': ' : ' · ',
      `${n} `,
      peerStateIcon(state),
      ` ${state}`,
    );
  }
  return parts;
}

const collator = new Intl.Collator('en', { numeric: true });

function compareAddresses(a, b) {
  return collator.compare(a.address, b.address) || a.port - b.port;
}

const speed = (bps) => (bps ? Formatter.speedBps(bps) : '');

// The columns of the peers table, in order.
//
// id: the class of its cells, and the column in the prefs
// header: the header's text
// name, help: the header's tooltip
//
// The functions take a row: { now, peer, state, tor }, where `state` is
// 'connected' or a `known_peer_states` entry.
//
// text: what the cell says
// draw: fills a cell that shows more than the text
// tip: the cell's tooltip
// value: what the column sorts by, if it is not the text
export const peer_columns = Object.freeze([
  {
    draw: (td, { peer, state }) => {
      if (state === 'connected') {
        td.dataset.encrypted = peer.is_encrypted;
      }
    },
    header: '',
    help: 'A lock means the connection is encrypted',
    id: 'encryption',
    name: 'Encryption',
    value: ({ peer }) => (peer.is_encrypted ? 1 : 0),
  },
  {
    header: 'Up',
    help: 'Upload speed to this peer',
    id: 'speed-up',
    name: 'Upload speed',
    text: ({ peer }) => speed(peer.rate_to_peer),
    value: ({ peer }) => peer.rate_to_peer ?? 0, // a known peer has no rates
  },
  {
    header: 'Down',
    help: 'Download speed from this peer',
    id: 'speed-down',
    name: 'Download speed',
    text: ({ peer }) => speed(peer.rate_to_client),
    value: ({ peer }) => peer.rate_to_client ?? 0,
  },
  {
    header: 'Done',
    help: 'How much of the torrent the peer has',
    id: 'percent-done',
    name: 'Done',
    text: ({ peer, state, tor }) => {
      if (state === 'connected') {
        return `${tor.getPeerPercent(peer).toWholeString()}%`;
      }
      return peer.is_seed ? '100%' : '';
    },
    value: ({ peer, state }) => {
      if (state === 'connected') {
        return peer.progress;
      }
      return peer.is_seed ? 1 : 0;
    },
  },
  {
    draw: (td, { peer, state }) =>
      td.replaceChildren(
        peerStateIcon(state),
        state === 'connected' ? ` ${peer.flag_str}` : '',
      ),
    header: 'Status',
    help: [
      `${peer_state_icons.connected} connected; also shows flags`,
      `${peer_state_icons.connecting} connecting`,
      `${peer_state_icons.waiting} waiting`,
      `${peer_state_icons.backoff} backoff`,
      `${peer_state_icons.idle} idle`,
      `${peer_state_icons.banned} banned or blocked`,
      'Hover a cell for details',
    ].join('\n'),
    id: 'status',
    name: 'Status',
    tip: (row) =>
      row.state === 'connected'
        ? ['Connected', peerStatusTitle(row.peer.flag_str)]
            .filter(Boolean)
            .join('\n')
        : knownPeerTooltip(row),
    // 'connected' is not in the list, so it sorts as 0, before the others
    value: ({ state }) => 1 + known_peer_states.indexOf(state),
  },
  {
    header: 'Address',
    help: "Peer's IP address; not-connected peers also show their listening port",
    id: 'peer-address',
    name: 'Address',
    text: ({ peer, state }) =>
      state === 'connected' ? peer.address : addressAndPort(peer),
    tip: ({ peer, state }) =>
      state === 'connected' ? peer.address : addressAndPort(peer),
  },
  {
    header: 'Client',
    help: 'Peer software; blank for not-connected peers',
    id: 'peer-app-name',
    name: 'Client',
    text: ({ peer, state }) => (state === 'connected' ? peer.client_name : ''),
    tip: ({ peer, state }) => (state === 'connected' ? peer.client_name : ''),
  },
]);

// Without a sort column, connected peers come first and not-connected
// ones follow by address. Ties fall back to the address so rows keep
// their place across refreshes.
export function sortPeerRows(rows, id, direction) {
  const column = peer_columns.find((col) => col.id === id);
  if (!column) {
    return [
      ...rows.filter(({ state }) => state === 'connected'),
      ...rows
        .filter(({ state }) => state !== 'connected')
        .toSorted((a, b) => compareAddresses(a.peer, b.peer)),
    ];
  }
  const sign = direction === Prefs.SortDescending ? -1 : 1;
  const value = column.value ?? column.text;
  const compare = (a, b) => {
    if (id === 'peer-address') {
      return compareAddresses(a.peer, b.peer);
    }
    const va = value(a);
    const vb = value(b);
    if (typeof va === 'string' || typeof vb === 'string') {
      return collator.compare(String(va), String(vb));
    }
    if (va === vb) {
      return 0;
    }
    return va < vb ? -1 : 1;
  };
  return rows.toSorted(
    (a, b) => sign * compare(a, b) || compareAddresses(a.peer, b.peer),
  );
}
