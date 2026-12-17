"""python -m kit_interaction_tool validate|extract|preview ARCHIVE [--out NEW_DIR]."""
import argparse
import json
import sys
import tarfile
import zstandard as zstd
from .archive import process

def main(argv=None):
    parser = argparse.ArgumentParser(description="Validate and inspect Kit history archives")
    parser.add_argument("command", choices=("validate", "extract", "preview"))
    parser.add_argument("archive")
    parser.add_argument("--out")
    args = parser.parse_args(argv)
    if args.command != "validate" and not args.out:
        parser.error("extract/preview requires --out pointing to a new directory")
    try:
        manifest = process(args.archive, args.out if args.command != "validate" else None,
                           preview=args.command == "preview")
        print(json.dumps({"valid": True, "records": manifest["selection"]["record_count"],
                          "evicted_records": manifest["session"]["evicted_records"],
                          "gaps": manifest["gaps"], "output": args.out}, ensure_ascii=False))
        return 0
    except (ValueError, OSError, EOFError, RuntimeError, tarfile.TarError, zstd.ZstdError) as error:
        print("invalid archive: " + str(error), file=sys.stderr)
        return 1

if __name__ == "__main__":
    raise SystemExit(main())
