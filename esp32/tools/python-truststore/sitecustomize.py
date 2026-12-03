"""Inject the OS native certificate trust store into Python's ssl module.

mise's standalone Python (python-build-standalone) uses bundled OpenSSL, which
does not consult the macOS System Keychain (e.g. corporate TLS proxy root CAs)
and enables strict X.509 checks in Python 3.13. Injecting truststore ensures
Python tools (idf_tools.py, idf.py, pip, etc.) verify TLS certificates against
the OS native trust store.
"""

try:
    try:
        import truststore
    except ImportError:
        from pip._vendor import truststore
    truststore.inject_into_ssl()
except Exception:
    pass
