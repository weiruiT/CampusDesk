"""Generate a self-signed TLS certificate for CampusDesk using `cryptography`."""

from __future__ import annotations

import argparse
import datetime as dt
import ipaddress
import socket
from pathlib import Path

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import rsa
from cryptography.x509.oid import ExtendedKeyUsageOID, NameOID


def detect_local_ips() -> list[ipaddress.IPv4Address | ipaddress.IPv6Address]:
    ips: dict[str, ipaddress.IPv4Address | ipaddress.IPv6Address] = {}

    def add(value: str) -> None:
        try:
            ip = ipaddress.ip_address(value.split("%")[0])
        except ValueError:
            return
        if ip.is_unspecified or ip.is_multicast:
            return
        ips.setdefault(str(ip), ip)

    try:
        for info in socket.getaddrinfo(socket.gethostname(), None):
            add(info[4][0])
    except OSError:
        pass

    for family, probe in (
        (socket.AF_INET, "192.168.0.1"),
        (socket.AF_INET6, "2001:4860:4860::8888"),
    ):
        try:
            s = socket.socket(family, socket.SOCK_DGRAM)
            try:
                s.connect((probe, 80))
                add(s.getsockname()[0])
            finally:
                s.close()
        except OSError:
            pass

    return list(ips.values())


def generate_cert(out_dir: Path, extra_ips: list[str] | None = None, days: int = 365) -> tuple[Path, Path]:
    key = rsa.generate_private_key(public_exponent=65537, key_size=2048)

    subject = issuer = x509.Name(
        [
            x509.NameAttribute(NameOID.COMMON_NAME, "CampusDesk Local Server"),
            x509.NameAttribute(NameOID.ORGANIZATION_NAME, "CampusDesk"),
        ]
    )

    san_entries: list[x509.GeneralName] = [
        x509.DNSName("localhost"),
        x509.IPAddress(ipaddress.ip_address("127.0.0.1")),
        x509.IPAddress(ipaddress.ip_address("::1")),
    ]
    seen = {"127.0.0.1", "::1"}
    for ip in detect_local_ips():
        if str(ip) not in seen:
            san_entries.append(x509.IPAddress(ip))
            seen.add(str(ip))
    for raw in extra_ips or []:
        raw = raw.strip()
        if not raw:
            continue
        ip = ipaddress.ip_address(raw)
        if str(ip) not in seen:
            san_entries.append(x509.IPAddress(ip))
            seen.add(str(ip))

    now = dt.datetime.now(dt.timezone.utc)
    cert = (
        x509.CertificateBuilder()
        .subject_name(subject)
        .issuer_name(issuer)
        .public_key(key.public_key())
        .serial_number(x509.random_serial_number())
        .not_valid_before(now - dt.timedelta(minutes=5))
        .not_valid_after(now + dt.timedelta(days=days))
        .add_extension(x509.SubjectAlternativeName(san_entries), critical=False)
        .add_extension(
            x509.BasicConstraints(ca=True, path_length=None), critical=True
        )
        .add_extension(
            x509.KeyUsage(
                digital_signature=True,
                content_commitment=False,
                key_encipherment=True,
                data_encipherment=False,
                key_agreement=False,
                key_cert_sign=True,
                crl_sign=False,
                encipher_only=False,
                decipher_only=False,
            ),
            critical=True,
        )
        .add_extension(
            x509.ExtendedKeyUsage(
                [ExtendedKeyUsageOID.SERVER_AUTH, ExtendedKeyUsageOID.CLIENT_AUTH]
            ),
            critical=False,
        )
        .sign(key, hashes.SHA256())
    )

    out_dir.mkdir(parents=True, exist_ok=True)
    cert_path = out_dir / "cert.pem"
    key_path = out_dir / "key.pem"
    cert_path.write_bytes(cert.public_bytes(serialization.Encoding.PEM))
    key_path.write_bytes(
        key.private_bytes(
            encoding=serialization.Encoding.PEM,
            format=serialization.PrivateFormat.TraditionalOpenSSL,
            encryption_algorithm=serialization.NoEncryption(),
        )
    )
    return cert_path, key_path


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Generate self-signed TLS cert for CampusDesk")
    parser.add_argument(
        "--out-dir",
        default=str(Path(__file__).resolve().parent),
        help="Output directory (default: server/)",
    )
    parser.add_argument(
        "--extra-ip",
        action="append",
        default=[],
        help="Additional IP address to include in SAN (repeatable)",
    )
    parser.add_argument("--days", type=int, default=365, help="Validity days (default 365)")
    args = parser.parse_args(argv)

    cert_path, key_path = generate_cert(Path(args.out_dir), args.extra_ip, args.days)
    print(f"Certificate: {cert_path}")
    print(f"Private key: {key_path}")
    print(f"Validity   : {args.days} days")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
