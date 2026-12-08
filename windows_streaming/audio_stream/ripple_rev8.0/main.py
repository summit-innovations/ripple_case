import beamformer as bf
from enum import Enum

class App_States(Enum):
    INIT = 0
    ADVERTISE = 1
    POLL_DEVICES = 2
    STREAM = 3
    
global current_state = App_States.INIT

def app_sm(args):
    while(1):
        #Transition
        match current_state:
            case App_States.INIT:
                # Immediately transition to INIT
                # Begin advertising
                0
            case App_States.ADVERTISE:
                # If phone is connected, transition to POLL_DEVICES
                0
            case App_States.POLL_DEVICES:
                # If hearing device is selected from the app, tell nRF5340 to connect to it, start the stream and transition to STREAM
                bf.main(args)
                # If phone was disconnected, transition to ADVERTISE
            case App_States.STREAM:
                # If hearing device was disconnected, stop stream and transition to POLL_DEVICES
                # If phone was disconnected, stop stream, disconnect from current device, and transition to ADVERTISE
                # How do I stop the stream?
                0
            case _:
                current_state = App_States.INIT
        #Actions
        match current_state:
            case App_States.INIT:
                # Do nothing? Reset something if necessary
                0
            case App_States.ADVERTISE:
                # Do nothing
                0
            case App_States.POLL_DEVICES:
                # Poll from LE audio what devices it has found
                # Display those devices to the app
                0
            case App_States.STREAM:
                # Do nothing
                0
            case _:
                current_state = App_States.INIT

if __name__ == "__main__":
    # Give options to find what input and output device to use
    args = bf.arg_parse()
    #Start SM
    app_sm(args)