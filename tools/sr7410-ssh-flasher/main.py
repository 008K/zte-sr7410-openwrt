"""
Entry point for SR7410 SSH Flasher Windows Desktop Executable.
"""

from app_gui import SR7410FlasherApp


def main() -> None:
    app = SR7410FlasherApp()
    app.mainloop()


if __name__ == "__main__":
    main()
