import time
import struct
import ctypes
from bcc import BPF
from rl_model import RLAgent

# The C struct format we defined in shared_defs.h
# unsigned int pid, unsigned int tgid, unsigned long run_time, 
# unsigned long wait_time, unsigned int state
TELEMETRY_FORMAT = "IIQQI" 

class AgentDaemon:
    def __init__(self, bpf_object_path):
        # In a real environment, we would load the compiled .o file via libbpf.
        # For this skeleton, we assume BCC compiles it from source or object.
        print("Loading eBPF Kernel Program...")
        # self.bpf = BPF(src_file=bpf_object_path) 
        
        self.agent = RLAgent()
        
        # State tracking per PID: {pid: [run_time, wait_time]}
        self.process_states = {}
        
    def process_telemetry(self, cpu, data, size):
        """
        Callback function for the eBPF Ring Buffer.
        Triggered every time a task is context switched.
        """
        event = struct.unpack(TELEMETRY_FORMAT, data)
        pid, tgid, run_time, wait_time, state = event
        
        # print(f"Received telemetry: PID={pid}, Wait={wait_time}ns")
        
        # 1. Update State
        current_state = [run_time, wait_time]
        
        # 2. RL Agent decides action based on current state
        action = self.agent.get_action(current_state)
        
        # 3. Translate action to weight change
        # Action 0: decrease, 1: keep, 2: increase
        weight_delta = 0
        if action == 0:
            weight_delta = -10
        elif action == 2:
            weight_delta = 10
            
        # 4. Update the eBPF Hash Map (Push back to kernel)
        if weight_delta != 0:
            self.update_kernel_weight(pid, weight_delta)
            
        # 5. Calculate Reward (Simplified: penalize high wait time)
        reward = -1 if wait_time > 1000000 else 1
        
        # 6. Store memory for training
        if pid in self.process_states:
            prev_state = self.process_states[pid]
            self.agent.remember(prev_state, action, reward, current_state)
            
        self.process_states[pid] = current_state

    def update_kernel_weight(self, pid, weight_delta):
        """
        Writes the new weight to the BPF_MAP_TYPE_HASH so the kernel 
        can use it for the next scheduling decision.
        """
        # weight_map = self.bpf.get_table("weight_map")
        # current_weight = weight_map[ctypes.c_uint32(pid)]
        # new_weight = current_weight.value + weight_delta
        # weight_map[ctypes.c_uint32(pid)] = ctypes.c_uint32(new_weight)
        pass # Commented out until we run in the actual Linux environment

    def run(self):
        print("Starting Userspace Control Plane Daemon...")
        # Attach ring buffer
        # self.bpf["telemetry_ringbuf"].open_ring_buffer(self.process_telemetry)
        
        print("Polling kernel for telemetry...")
        try:
            while True:
                # Poll ring buffer
                # self.bpf.ring_buffer_poll()
                
                # Periodically train the RL model on past experiences
                self.agent.train(batch_size=32)
                time.sleep(0.01)
                
        except KeyboardInterrupt:
            print("Daemon stopping.")

if __name__ == "__main__":
    daemon = AgentDaemon("../bpf/scheduler.bpf.c")
    daemon.run()
