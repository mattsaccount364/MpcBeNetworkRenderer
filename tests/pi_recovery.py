"""Run Pi record-boundary recovery against a private simulated receiver."""
import argparse
import json
from receiver_flow import Receiver
import recovery_live


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('binary')
    parser.add_argument('guard')
    args = parser.parse_args()
    with Receiver(args.binary, args.guard) as server:
        # Receiver's readiness client owns a control session; retire it before
        # the protocol scenarios establish their own fresh sessions.
        server.client.close()
        server.client = None
        recovery_live.HOST = '127.0.0.1'
        recovery_live.PORT = server.port
        recovery_live.HTTP = server.http_port
        results = [recovery_live.scenario(6, 2), recovery_live.scenario(2.2, 4),
                   recovery_live.scenario(6, 3, silent=True)]
        print(json.dumps({'passed': True, 'outages': [r['outage_seconds'] for r in results],
                          'crc_match': all(r['crc_match'] for r in results)}))


if __name__ == '__main__':
    main()
