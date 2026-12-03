"""Open an existing QNX experiment dashboard; never starts QEMU or calls an API."""
import argparse
from pathlib import Path
import sys
import time
import webbrowser

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/'host'))
from benchmark_dashboard import Dashboard, latest_run, make_server


def main(args):
    run = args.run or latest_run()
    dashboard = Dashboard(run)
    dashboard.snapshot()
    with make_server(dashboard,args.port) as server:
        url = f'http://127.0.0.1:{server.server_port}/'
        print(f'Dashboard: {url}\nRead-only recording: {run}\nCtrl+C closes this viewer only.',flush=True)
        if not args.no_browser:
            try:
                webbrowser.open(url)
            except OSError:
                print('Open the Dashboard URL in your browser.',flush=True)
        # Closing the tab stops polling. Retire this observer after two idle minutes.
        while time.monotonic()-server.last_request < args.idle_seconds:
            server.handle_request()
    return 0


if __name__=='__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--run',type=Path)
    parser.add_argument('--port',type=int,default=0)
    parser.add_argument('--no-browser',action='store_true')
    parser.add_argument('--idle-seconds',type=int,default=120)
    args = parser.parse_args()
    if not 0<=args.port<=65535 or not 10<=args.idle_seconds<=86400:
        parser.error('port: 0..65535; idle-seconds: 10..86400')
    try:
        raise SystemExit(main(args))
    except KeyboardInterrupt:
        raise SystemExit(0)
    except (OSError,ValueError) as error:
        print(f'Dashboard could not start: {error}',file=sys.stderr)
        raise SystemExit(2)
