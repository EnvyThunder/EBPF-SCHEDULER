import torch
import torch.nn as nn
import torch.optim as optim
import random
from collections import deque
import numpy as np

class DQNScheduler(nn.Module):
    """
    A simple Deep Q-Network for CPU Scheduling.
    Input state: [run_time, wait_time] of a process.
    Output action: 0 (decrease weight), 1 (keep weight), 2 (increase weight)
    """
    def __init__(self, state_dim=2, action_dim=3):
        super(DQNScheduler, self).__init__()
        self.fc1 = nn.Linear(state_dim, 64)
        self.fc2 = nn.Linear(64, 64)
        self.fc3 = nn.Linear(64, action_dim)

    def forward(self, x):
        x = torch.relu(self.fc1(x))
        x = torch.relu(self.fc2(x))
        return self.fc3(x)

class RLAgent:
    def __init__(self):
        self.model = DQNScheduler()
        self.optimizer = optim.Adam(self.model.parameters(), lr=0.001)
        self.criterion = nn.MSELoss()
        
        # Hyperparameters
        self.epsilon = 1.0       # Exploration rate
        self.epsilon_decay = 0.995
        self.epsilon_min = 0.01
        self.gamma = 0.95        # Discount factor
        self.memory = deque(maxlen=2000)
        
    def get_action(self, state):
        """
        Epsilon-greedy action selection.
        """
        if np.random.rand() <= self.epsilon:
            return random.randrange(3) # Explore: Random action (0, 1, or 2)
        
        state_tensor = torch.FloatTensor(state).unsqueeze(0)
        with torch.no_grad():
            q_values = self.model(state_tensor)
        return torch.argmax(q_values).item() # Exploit: Best action
    
    def remember(self, state, action, reward, next_state):
        self.memory.append((state, action, reward, next_state))
        
    def train(self, batch_size=32):
        if len(self.memory) < batch_size:
            return
            
        batch = random.sample(self.memory, batch_size)
        states, actions, rewards, next_states = zip(*batch)
        
        states = torch.FloatTensor(states)
        actions = torch.LongTensor(actions).unsqueeze(1)
        rewards = torch.FloatTensor(rewards)
        next_states = torch.FloatTensor(next_states)
        
        # Current Q values
        current_q = self.model(states).gather(1, actions).squeeze()
        
        # Max future Q values
        with torch.no_grad():
            max_next_q = self.model(next_states).max(1)[0]
        
        # Target Q values
        target_q = rewards + (self.gamma * max_next_q)
        
        # Compute loss and update
        loss = self.criterion(current_q, target_q)
        self.optimizer.zero_grad()
        loss.backward()
        self.optimizer.step()
        
        # Decay epsilon
        if self.epsilon > self.epsilon_min:
            self.epsilon *= self.epsilon_decay
