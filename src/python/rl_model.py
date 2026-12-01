"""
Deep Q-Network used by the Neural CPU Scheduler agent.

One small MLP is shared by every task (parameter sharing): it maps a task's
normalized state to Q-values for 3 actions:
    0 = decrease weight (x0.8), 1 = keep, 2 = increase weight (x1.25)

Standard DQN stabilizers are included: replay memory, a target network,
Huber loss, gradient clipping, and epsilon-greedy exploration with decay.
"""
import os
import random
from collections import deque

import numpy as np
import torch
import torch.nn as nn
import torch.optim as optim

STATE_DIM = 7
ACTION_DIM = 3


class DQN(nn.Module):
    def __init__(self, state_dim=STATE_DIM, action_dim=ACTION_DIM, hidden=64):
        super().__init__()
        self.net = nn.Sequential(
            nn.Linear(state_dim, hidden),
            nn.ReLU(),
            nn.Linear(hidden, hidden),
            nn.ReLU(),
            nn.Linear(hidden, action_dim),
        )

    def forward(self, x):
        return self.net(x)


class RLAgent:
    def __init__(
        self,
        lr=1e-3,
        gamma=0.9,
        epsilon=1.0,
        epsilon_min=0.05,
        epsilon_decay=0.9995,
        memory_size=50_000,
        batch_size=64,
        target_sync=500,
    ):
        self.model = DQN()
        self.target = DQN()
        self.target.load_state_dict(self.model.state_dict())
        self.target.eval()

        self.optimizer = optim.Adam(self.model.parameters(), lr=lr)
        self.loss_fn = nn.SmoothL1Loss()  # Huber: robust to reward outliers

        self.gamma = gamma
        self.epsilon = epsilon
        self.epsilon_min = epsilon_min
        self.epsilon_decay = epsilon_decay
        self.batch_size = batch_size
        self.target_sync = target_sync

        self.memory = deque(maxlen=memory_size)
        self.train_steps = 0
        self.last_loss = None

    # ------------------------------------------------------------------ acting
    def act(self, state, greedy=False):
        """Epsilon-greedy action for one state (list/array of STATE_DIM floats)."""
        if not greedy and random.random() < self.epsilon:
            return random.randrange(ACTION_DIM)
        with torch.no_grad():
            q = self.model(torch.as_tensor(state, dtype=torch.float32).unsqueeze(0))
        return int(q.argmax(dim=1).item())

    def act_batch(self, states, greedy=False):
        """Actions for many tasks at once (one forward pass)."""
        if not states:
            return []
        with torch.no_grad():
            q = self.model(torch.as_tensor(np.asarray(states), dtype=torch.float32))
        best = q.argmax(dim=1).tolist()
        if greedy:
            return best
        return [
            random.randrange(ACTION_DIM) if random.random() < self.epsilon else a
            for a in best
        ]

    # ---------------------------------------------------------------- learning
    def remember(self, state, action, reward, next_state):
        self.memory.append((state, action, reward, next_state))

    def train_step(self):
        """One gradient step on a random minibatch. Returns loss or None."""
        if len(self.memory) < self.batch_size:
            return None

        batch = random.sample(self.memory, self.batch_size)
        states, actions, rewards, next_states = zip(*batch)
        states = torch.as_tensor(np.asarray(states), dtype=torch.float32)
        actions = torch.as_tensor(actions, dtype=torch.int64).unsqueeze(1)
        rewards = torch.as_tensor(rewards, dtype=torch.float32)
        next_states = torch.as_tensor(np.asarray(next_states), dtype=torch.float32)

        q = self.model(states).gather(1, actions).squeeze(1)
        with torch.no_grad():
            # Bellman target uses the slow-moving target network
            target = rewards + self.gamma * self.target(next_states).max(dim=1).values

        loss = self.loss_fn(q, target)
        self.optimizer.zero_grad()
        loss.backward()
        nn.utils.clip_grad_norm_(self.model.parameters(), 10.0)
        self.optimizer.step()

        self.train_steps += 1
        if self.train_steps % self.target_sync == 0:
            self.target.load_state_dict(self.model.state_dict())
        self.epsilon = max(self.epsilon_min, self.epsilon * self.epsilon_decay)
        self.last_loss = float(loss.item())
        return self.last_loss

    # ------------------------------------------------------------- persistence
    def save(self, path):
        os.makedirs(os.path.dirname(os.path.abspath(path)), exist_ok=True)
        torch.save(
            {
                "model": self.model.state_dict(),
                "epsilon": self.epsilon,
                "train_steps": self.train_steps,
            },
            path,
        )

    def load(self, path):
        ckpt = torch.load(path, map_location="cpu")
        self.model.load_state_dict(ckpt["model"])
        self.target.load_state_dict(ckpt["model"])
        self.epsilon = ckpt.get("epsilon", self.epsilon_min)
        self.train_steps = ckpt.get("train_steps", 0)
