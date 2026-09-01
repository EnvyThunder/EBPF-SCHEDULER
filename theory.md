# Reinforcement Learning & DQN Theory: CPU Scheduling

This document explains the Reinforcement Learning (RL) concepts used in the `rl_model.py` agent. It is designed as a crash course to help you defend the ML architecture during your interview.

---

## 1. The Core Loop of Reinforcement Learning

Unlike Supervised Learning (where you give the model the "correct" answers to learn from), Reinforcement Learning learns by trial and error. The model interacts with a system, makes decisions, and receives a "score" (reward) based on how good the decision was. 

There are 5 core components to any RL problem:
1. **Agent:** Our PyTorch model (`rl_model.py`).
2. **Environment:** The Linux Kernel's CPU Scheduler.
3. **State ($S$):** What the Agent sees. In our case, the State is the `[run_time, wait_time]` of a specific process.
4. **Action ($A$):** What the Agent does. In our case, the Action is changing the process's priority weight (Decrease=0, Maintain=1, Increase=2).
5. **Reward ($R$):** The score. If the process's `wait_time` drops after our action, we give a positive reward. If it starves, we give a negative reward (punishment).

---

## 2. Q-Learning and The Bellman Equation

In traditional **Q-Learning**, the Agent builds a giant "cheat sheet" table (a Q-Table). 
The table has a row for every possible State, and a column for every possible Action. The numbers inside the table are called **Q-Values**. A Q-Value represents the *predicted future reward* of taking a specific action in a specific state.

The Agent updates this table using the **Bellman Equation**:
> $Q(S, A) = R + \gamma * \max(Q(S', a))$

*In plain English:* The value of doing Action $A$ right now is equal to the immediate Reward ($R$) plus the highest possible reward I can get in the *next* step ($\gamma$ is just a discount factor to prioritize immediate rewards).

---

## 3. Why *Deep* Q-Networks (DQN)?

**The Problem with standard Q-Learning:**
In our CPU scheduler, the State is `[run_time, wait_time]`. These are continuous numbers in nanoseconds. There are billions of possible combinations! We cannot build a Q-Table with a billion rows; it would use too much RAM and take forever to search.

**The DQN Solution:**
Instead of a table, we use a **Deep Neural Network** (PyTorch) to *guess* the Q-Values. 
*   **Input:** The state array `[run_time, wait_time]`.
*   **Hidden Layers:** Neural network math (ReLU activations).
*   **Output:** 3 numbers representing the predicted Q-Values for our 3 actions (Decrease, Maintain, Increase).

The Agent simply looks at the 3 outputs and picks the action with the highest predicted score.

---

## 4. Exploration vs. Exploitation (Epsilon-Greedy)

If the AI only ever picked the action with the highest predicted score, it might find a "mediocre" strategy and stick with it forever, never discovering that an even better strategy exists. 

To solve this, we use an **$\epsilon$-greedy (Epsilon-Greedy)** strategy:
*   **Epsilon ($\epsilon$)** is a probability (e.g., 100% or 1.0 at the very start).
*   When the Agent needs to make a decision, it rolls a dice. 
*   If the dice rolls under $\epsilon$, the Agent takes a **totally random action** (Exploration).
*   If the dice rolls over $\epsilon$, the Agent takes the **best predicted action** (Exploitation).

As the Agent learns over time, we slowly shrink $\epsilon$ (Epsilon Decay) down to 1%. This means it starts out acting like a chaotic toddler trying random things, and slowly turns into a master scheduler that only relies on its trained Neural Network.

---

## 5. Replay Memory

If we train the Neural Network immediately after every single CPU context switch, the model will "forget" old lessons and overfit to whatever just happened a millisecond ago. 

Instead, our Agent saves every experience `(State, Action, Reward, Next_State)` into a **Replay Memory** array. Then, during training, it pulls a random batch of 32 past experiences from the memory and trains the neural network on them all at once. This stabilizes the training process dramatically.
