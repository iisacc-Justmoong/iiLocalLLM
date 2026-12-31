"""Build deterministic compressed C++ data from the two original catalogs."""
import json
from pathlib import Path
import sys
import zlib


def emit(catalog: Path, output: Path) -> None:
    """Fail at build time if a required catalog is malformed or oversized."""
    parts = ['#include "CatalogBytes.h"\n#include <stdexcept>\n#include <zlib.h>\n',
             'namespace iiLocalLLM::detail {\n']
    for file, function in (("parameters.json", "parameterBytes"), ("registry.json", "registryBytes")):
        raw = (catalog / file).read_bytes()
        if len(raw) > 32 * 1024 * 1024 or not isinstance(json.loads(raw), dict):
            raise ValueError(f"Invalid built-in catalog {file}")
        payload = zlib.compress(raw, 9)
        parts.append(f"std::string {function}() {{\n    static constexpr unsigned char data[] = {{\n")
        for offset in range(0, len(payload), 64):
            parts.append(",".join(map(str, payload[offset:offset + 64])) + ",\n")
        parts.append("    };\n")
        parts.append(f"    uLongf size = {len(raw)};\n")
        parts.append("    std::string result(size, '\\0');\n"
                     "    if (uncompress(reinterpret_cast<Bytef*>(result.data()), &size, data, sizeof(data)) != Z_OK"
                     " || size != result.size()) throw std::runtime_error(\"Cannot decode catalog\");\n"
                     "    return result;\n}\n")
    parts.append("}\n")
    output.write_text("".join(parts), encoding="utf-8")


if __name__ == "__main__":
    emit(Path(sys.argv[1]), Path(sys.argv[2]))
