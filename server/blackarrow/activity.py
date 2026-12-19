"""Console activity. Never pass request bodies, credentials or raw paths."""
import logging

log = logging.getLogger("rs3.live")


def configure():
    handler = logging.StreamHandler()
    handler.setFormatter(logging.Formatter("%(asctime)s  %(message)s", "%H:%M:%S"))
    log.addHandler(handler)
    log.setLevel(logging.INFO)
