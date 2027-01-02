import argparse
import hashlib
import json
from pathlib import Path
from zipfile import ZIP_DEFLATED, ZipFile


def package_release(artifacts, environments, titles):
  firmware_files = {}
  # Match specific environments before their prefixes, e.g. esp32_c6_ethernet.
  prefixes = sorted(environments, key=len, reverse=True)
  for firmware in sorted(artifacts.glob("firmware_*.factory.bin")):
    environment = next((
      name for name in prefixes if firmware.name.startswith(f"firmware_{name}_")
    ), None)
    if environment is None:
      raise ValueError(f"Unexpected factory image: {firmware.name}")
    if environment in firmware_files:
      raise ValueError(f"Multiple factory images for {environment}")
    firmware_files[environment] = firmware

  version = None
  archives = {}
  manifest = []
  for environment in environments:
    if environment == "all" or environment in archives:
      raise ValueError(f"Conflicting archive name for {environment}")
    title = titles.get(environment)
    if not isinstance(title, str) or not title.strip():
      raise ValueError(f"Title missing for {environment}")
    firmware = firmware_files.get(environment)
    if firmware is None:
      raise ValueError(f"Factory image missing for {environment}")
    board_version = firmware.name.removeprefix(f"firmware_{environment}_").removesuffix(".factory.bin")
    if not board_version or (version is not None and board_version != version):
      raise ValueError(f"Invalid or inconsistent release version: {firmware.name}")
    version = board_version

    filesystem = artifacts / f"filesystem_{environment}_{version}.bin"
    files = [
      artifacts / f"firmware_{environment}_{version}.bin",
      firmware,
      filesystem,
      artifacts / f"firmware_{environment}_{version}.elf",
    ]
    for path in files:
      if not path.is_file() or not path.stat().st_size:
        raise ValueError(f"Release file missing or empty: {path.name}")

    archive = artifacts / f"OTGateway_{version}_{environment}.zip"
    archives[environment] = (archive, files)
    manifest.append({
      "name": title,
      "env": environment,
      "archive": archive.name,
      "files": [
        {
          "address": "0x0",
          "name": firmware.name,
          "hash": hashlib.sha256(firmware.read_bytes()).hexdigest(),
        },
        {
          "address": "0x370000",
          "name": filesystem.name,
          "hash": hashlib.sha256(filesystem.read_bytes()).hexdigest(),
        },
      ],
    })

  with ZipFile(artifacts / f"OTGateway_{version}_all.zip", "w", ZIP_DEFLATED) as combined:
    for environment, (archive, files) in archives.items():
      with ZipFile(archive, "w", ZIP_DEFLATED) as board:
        for path in files:
          board.write(path, path.name)
          combined.write(path, f"{environment}/{path.name}")

  output = artifacts / "webflasher.json"
  output.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")


def main():
  parser = argparse.ArgumentParser(description="Package release archives and generate the Web Flasher manifest")
  parser.add_argument("--envs", required=True, type=json.loads)
  parser.add_argument("--titles", required=True, type=json.loads)
  parser.add_argument("--artifacts", type=Path, default=Path("artifacts"))
  args = parser.parse_args()
  if not isinstance(args.envs, list) or not args.envs:
    parser.error("--envs must be a nonempty JSON array")
  if not isinstance(args.titles, dict):
    parser.error("--titles must be a JSON object")

  try:
    package_release(args.artifacts, args.envs, args.titles)
  except ValueError as error:
    parser.error(str(error))


if __name__ == "__main__":
  main()
