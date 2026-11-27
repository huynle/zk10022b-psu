"""Exception types shared by sources and the recorder."""


class SourceError(Exception):
    """A transient failure talking to the source (network, timeout, process death...)."""


class ToolError(SourceError):
    """The tool ran but returned an MCP result with isError=true."""

    def __init__(self, message, code=None, payload=None):
        super().__init__(message)
        self.code = code
        self.payload = payload


class AuthError(SourceError):
    """HTTP 401/403: retrying cannot help, the recorder stops."""


class ConfigError(Exception):
    """Bad configuration (e.g. token env var missing). Never contains secrets."""
