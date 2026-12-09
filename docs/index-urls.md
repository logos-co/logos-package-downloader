# Index

A repository can publish its index on Logos Storage and over HTTP. The client
gets the index the same way it downloads a package: it follows the download
source, and it falls back from Logos Storage to HTTP.

## URLs

- `logos-repo.json` can list the URLs of its index in `indexUrls`.
- A URL is either `logos:<network>:<key>` or an HTTP URL.
- In a `logos:` URL, the key is a dataset CID or a name key.
- A name key is resolved to a dataset CID first. The client then downloads
  this CID.
- `indexUrl` stays in `logos-repo.json`. It is still required. Older
  clients read only `indexUrl`.
- When `indexUrls` isn't a list, the client ignores it.

## Download source

- The storage URL is the `logos:` entry of `indexUrls` on the storage node's
  network.
- The HTTP URL is the HTTP entry of `indexUrls`. When `indexUrls` doesn't
  have one, it is `indexUrl`.

| Download source | URLs tried |
|-----------------|------------|
| `any`   | the storage URL, then the HTTP URL |
| `logos` | the storage URL only: HTTP is never used |
| `http`  | the HTTP URL only: the storage node is never used |

A repository without `indexUrls` gets its index from `indexUrl` over HTTP,
whatever the download source.

- With `any`, the storage URL is used only when the storage node is already
  running: a catalog read never starts it. With `logos`, a catalog read may
  start it.
- Icons stay on HTTP whatever the source: `icon.path` is resolved against
  `indexUrl`.
- Reads of one repository's index that overlap share a single fetch. A
  change of download source or a refresh drops the cached indexes; a fetch
  that was running then serves its callers but isn't cached.

## Failures

- A name that doesn't resolve fails: a peer didn't reply, or the name doesn't
  have a record. With `any`, the client then tries the HTTP URL.
- When the storage node isn't running, or runs on another network, the
  client can't use the storage URL. With `logos`, the index fetch fails with
  this reason. With `any`, the client uses the HTTP URL, and
  `indexStorageError` keeps this reason.
- When every URL tried fails, the index fetch fails. The error gives each
  URL that failed, with the reason.
- With `logos`, when there is no storage URL, the index fetch fails.
