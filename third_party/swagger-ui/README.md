# Swagger UI

Vendored from the official Swagger UI v5.36.0 distribution:
https://github.com/swagger-api/swagger-ui/tree/v5.36.0/dist

`provenance.json` records the exact source URLs, sizes and SHA-256 checksums.
`LICENSE` and `NOTICE` cover Swagger UI; `swagger-ui-bundle.js.LICENSE.txt`
contains bundled dependency notices. Distribution files are retained unmodified.

Only the JavaScript bundle and CSS are embedded in xunsearch2. The service's
`docs/api-ui.html` initializes the bundle using the same-origin `/openapi.json`,
with external validation and query-string configuration disabled. No npm, CDN
or network download is needed at build or runtime.
