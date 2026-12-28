# SPDX-License-Identifier: GPL-2.0-only
"""Verify installed signed ARM64 kernel modules without private key access.

The returned dictionary contains only public digests and the release name.
No output is printed and no signing private key is opened.
"""
import base64
from hashlib import sha256
import re
from pathlib import Path, PurePosixPath
import shutil
import struct
import subprocess
import tempfile


MODULE_SIGNATURE = b"~Module signature appended~\n"
PKEY_ID_PKCS7 = 2
EM_AARCH64 = 183
ET_REL = 1
_ELF_HEADER = struct.Struct("<16sHHIQQQIHHHHHH")
_ELF_SECTION = struct.Struct("<IIQQQQIIQQ")
_MODULE_SIGNATURE_INFO = struct.Struct(">8BI")
_VERMAGIC = b" SMP preempt mod_unload modversions aarch64"


def _require(condition, message):
    if not condition:
        raise ValueError(message)


def _openssl():
    executable = shutil.which("openssl")
    if executable is None:
        raise RuntimeError("OpenSSL is required for module signature verification")
    return executable


def _check_cms_sha512(signature, name):
    # Let the same OpenSSL that verifies the signature decode the CMS.
    # Kbuild writes detached SignedData with exactly one signer.
    result = subprocess.run(
        [_openssl(), "cms", "-inform", "DER", "-cmsout", "-print"],
        input=signature, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
        timeout=30, check=False)
    _require(result.returncode == 0 and b"eContent: <ABSENT>" in result.stdout,
             f"{name}: expected detached PKCS#7 signature")
    # Match the Linux 4.14 VERIFYING_MODULE_SIGNATURE policy: detached
    # pkcs7-data, no authenticated attributes, RSA PKCS#1 v1.5.
    for field in (rb"eContentType: pkcs7-data ", rb"signedAttrs:\s*<ABSENT>",
                  rb"signatureAlgorithm:\s*algorithm: rsaEncryption "):
        _require(re.search(rb"(?m)^\s*" + field, result.stdout),
                 f"{name}: incompatible module signature format")
    algorithms = re.findall(rb"(?m)^\s*digestAlgorithms?:\s*algorithm: (\S+)", result.stdout)
    _require(algorithms == [b"sha512", b"sha512"], f"{name}: expected SHA-512")


def _split_signed_module(data, name):
    marker = MODULE_SIGNATURE
    _require(data.endswith(marker), f"{name}: missing module signature trailer")
    metadata_start = len(data) - len(marker) - _MODULE_SIGNATURE_INFO.size
    _require(metadata_start >= 0, f"{name}: truncated module signature trailer")
    fields = _MODULE_SIGNATURE_INFO.unpack_from(data, metadata_start)
    algo, digest, id_type, signer_len, key_id_len, pad0, pad1, pad2, sig_len = fields
    _require(id_type == PKEY_ID_PKCS7 and algo == 0 and digest == 0
             and signer_len == 0 and key_id_len == 0
             and pad0 == 0 and pad1 == 0 and pad2 == 0,
             f"{name}: invalid module signature information")
    _require(0 < sig_len < metadata_start,
             f"{name}: invalid module signature length")
    content_len = metadata_start - sig_len
    _require(content_len > 0, f"{name}: empty signed module content")
    return data[:content_len], data[content_len:metadata_start]


def _check_module_elf(content, release, name):
    _require(content[:4] == b"\x7fELF" and len(content) >= _ELF_HEADER.size,
             f"{name}: not an ELF module")
    ident = content[:16]
    _require(ident[4] == 2 and ident[5] == 1 and ident[6] == 1,
             f"{name}: not a little-endian ELF64 module")
    (_, kind, machine, version, _entry, _phoff, sections_offset, _flags,
     header_size, _phentsize, _phnum, section_size, section_count,
     names_index) = _ELF_HEADER.unpack_from(content, 0)
    _require(kind == ET_REL, f"{name}: not a relocatable kernel module")
    _require(machine == EM_AARCH64, f"{name}: not an ARM64 kernel module")
    _require(version == 1 and header_size == _ELF_HEADER.size
             and section_size == _ELF_SECTION.size,
             f"{name}: invalid ELF header")
    _require(sections_offset > 0 and section_count > 0
             and names_index < section_count,
             f"{name}: missing ELF section table")
    _require(sections_offset + section_count * section_size <= len(content),
             f"{name}: truncated ELF section table")
    sections = [
        _ELF_SECTION.unpack_from(content, sections_offset + i * section_size)
        for i in range(section_count)
    ]
    names_section = sections[names_index]
    names_offset, names_size = names_section[4], names_section[5]
    _require(names_section[1] == 3 and names_offset <= len(content)
             and names_size <= len(content) - names_offset,
             f"{name}: invalid ELF section name table")

    def section_name(section):
        offset = section[0]
        _require(offset < names_size, f"{name}: invalid ELF section name")
        start = names_offset + offset
        end = content.find(b"\0", start, names_offset + names_size)
        _require(end >= start, f"{name}: unterminated ELF section name")
        return content[start:end]

    modinfo = None
    for section in sections:
        section_name_bytes = section_name(section)
        _require(not section_name_bytes.startswith((b".debug", b".zdebug")),
                 f"{name}: module is not stripped")
        if section_name_bytes == b".modinfo":
            _require(modinfo is None, f"{name}: duplicate ELF .modinfo section")
            section_type, offset, size = section[1], section[4], section[5]
            _require(section_type == 1 and offset <= len(content)
                     and size <= len(content) - offset,
                     f"{name}: invalid ELF .modinfo section")
            modinfo = content[offset:offset + size]
    _require(modinfo is not None, f"{name}: missing ELF .modinfo section")
    entries = [entry for entry in modinfo.split(b"\0") if entry]
    vermagics = [entry[len(b"vermagic="):] for entry in entries
                 if entry.startswith(b"vermagic=")]
    _require(len(vermagics) == 1, f"{name}: missing or duplicate vermagic")
    _require(vermagics[0] == release.encode("ascii") + _VERMAGIC,
             f"{name}: vermagic does not match the modular kernel")


def _certificate_der(cert_path, name):
    _require(not cert_path.is_symlink() and cert_path.is_file(), f"{name}: missing signing certificate")
    try:
        raw = cert_path.read_bytes()
    except OSError as exc:
        raise ValueError(f"{name}: unreadable signing certificate") from exc
    _require(b"PRIVATE KEY" not in raw,
             f"{name}: signing certificate contains private key material")
    openssl = _openssl()
    if b"-----BEGIN CERTIFICATE-----" in raw:
        _require(raw.count(b"-----BEGIN CERTIFICATE-----") == 1
                 and raw.count(b"-----END CERTIFICATE-----") == 1,
                 f"{name}: expected one signing certificate")
        result = subprocess.run(
            [openssl, "x509", "-in", str(cert_path), "-outform", "DER"],
            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL, timeout=30, check=False)
        _require(result.returncode == 0 and result.stdout,
                 f"{name}: invalid signing certificate")
        return result.stdout
    result = subprocess.run(
        [openssl, "x509", "-inform", "DER", "-in", str(cert_path),
         "-outform", "DER"],
        stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL, timeout=30, check=False)
    _require(result.returncode == 0 and result.stdout == raw,
             f"{name}: invalid signing certificate")
    return raw


def _certificate_pem(der):
    encoded = base64.b64encode(der).decode("ascii")
    lines = "\n".join(encoded[i:i + 64] for i in range(0, len(encoded), 64))
    return (f"-----BEGIN CERTIFICATE-----\n{lines}\n"
            "-----END CERTIFICATE-----\n").encode("ascii")


def _validate_release(release):
    _require(isinstance(release, str) and release and release.isascii()
             and release not in (".", "..") and release.strip() == release
             and not any(ch in release for ch in "/\\\0"),
             "Invalid kernel release")


def _validate_module_name(name):
    _require(isinstance(name, str) and name and name.isascii()
             and not any(ord(ch) < 32 for ch in name)
             and "\\" not in name,
             f"Invalid module path: {name!r}")
    path = PurePosixPath(name)
    _require(path.is_absolute() is False and path.as_posix() == name
             and ".." not in path.parts and "." not in path.parts
             and path.suffix == ".ko",
             f"Invalid module path: {name!r}")
    return path


def _installed_modules(root, expected):
    try:
        paths = list(root.rglob("*.ko"))
    except OSError as exc:
        raise ValueError("Unable to inspect installed modules") from exc
    installed = {path.relative_to(root).as_posix() for path in paths}
    missing = sorted(expected - installed)
    unexpected = sorted(installed - expected)
    _require(not missing and not unexpected,
             f"Missing modules {missing}, unexpected modules {unexpected}")


def verify_signatures(out, release, modules):
    """Verify signed installed modules and return public SHA-256 digests.

    The result contains the release, the signer certificate SHA-256 and a
    mapping of each module path relative to the installed kernel directory
    to the SHA-256 of the complete signed, installed module file.
    """
    out = Path(out)
    _validate_release(release)
    _require(isinstance(modules, (list, tuple)) and modules,
             "No modules specified")
    paths = {}
    for name in modules:
        path = _validate_module_name(name)
        _require(name not in paths, f"Duplicate module path: {name}")
        paths[name] = path

    root = out / "modinst/lib/modules" / release / "kernel"
    _require(root.is_dir(), "Missing installed module directory")
    root_resolved = root.resolve()
    _installed_modules(root, set(paths))

    cert_name = "signing_key.x509"
    cert_der = _certificate_der(out / "certs" / cert_name, cert_name)
    image_path = out / "arch/arm64/boot/Image"
    _require(image_path.is_file(), "Missing kernel Image")
    try:
        image = image_path.read_bytes()
    except OSError as exc:
        raise ValueError("Unable to read kernel Image") from exc
    _require(cert_der in image,
             "Signing certificate is not pinned to arch/arm64/boot/Image")
    cert_digest = sha256(cert_der).hexdigest()

    module_hashes = {}
    with tempfile.TemporaryDirectory(prefix="j706f-module-sig-") as temporary:
        temp = Path(temporary)
        cert_pem_path = temp / "certificate.pem"
        cert_pem_path.write_bytes(_certificate_pem(cert_der))
        content_path = temp / "module.bin"
        signature_path = temp / "signature.der"
        for name in sorted(paths):
            module_path = root.joinpath(*paths[name].parts)
            _require(not module_path.is_symlink()
                     and module_path.resolve() == root_resolved.joinpath(*paths[name].parts)
                     and module_path.is_file(),
                     f"Invalid module file: {name}")
            try:
                data = module_path.read_bytes()
            except OSError as exc:
                raise ValueError(f"Unable to read module: {name}") from exc
            content, signature = _split_signed_module(data, name)
            _check_module_elf(content, release, name)
            _check_cms_sha512(signature, name)
            content_path.write_bytes(content)
            signature_path.write_bytes(signature)
            result = subprocess.run(
                [_openssl(), "cms", "-verify", "-binary", "-inform", "DER",
                 "-in", str(signature_path), "-content", str(content_path),
                 "-nointern", "-certfile", str(cert_pem_path),
                 "-CAfile", str(cert_pem_path),
                 "-no-CApath", "-no-CAstore", "-purpose", "any",
                 "-no_check_time"],
                stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL, timeout=60, check=False)
            _require(result.returncode == 0,
                     f"{name}: CMS signature verification failed")
            module_hashes[name] = sha256(data).hexdigest()

    return {
        "release": release,
        "cert_sha256": cert_digest,
        "signer_cert_sha256": cert_digest,
        "modules": module_hashes,
    }
