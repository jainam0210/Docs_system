---
description: AI rules derived by SpecStory from the project AI interaction history
globs: *
---

## PROJECT DOCUMENTATION & CONTEXT SYSTEM

This section contains general project information, background, and context to guide the AI assistant. It includes project goals, descriptions, and any relevant documentation.

### Project Introduction

LangOS is entering the document collaboration market with a system composed of User Clients, a Name Server, and Storage Servers. The system must allow concurrent access to files, with sentence-level locking for edits. The goal is a Christmas launch for the MVP.

### Core Components

*   **User Clients:** Interface for users to interact with files (create, view, read, write, delete, etc.). Multiple clients can run concurrently.
*   **Name Server:** Central coordinator, handling communication between clients and storage servers. Maintains the mapping between file names and their storage locations. A single instance runs at any point. Failure is out of scope (system down).
*   **Storage Servers:** Store and retrieve file data, ensuring durability, persistence, and efficient access. Support concurrent access.

User Clients and Storage Servers can disconnect and reconnect at any time.

### The File

Files are text-only, composed of sentences, which are sequences of words ending with a period (.), exclamation mark (!), or question mark (?). Words are separated by spaces. There is no limit on file size or the number of files. Concurrent access is supported, but sentence-level locking is enforced during edits. A word is defined as a sequence of ASCII characters without spaces.

### User Functionalities

*   **View files:**

    ```
    VIEW  # Lists all files user has access to
    VIEW -a # Lists all files on the system
    VIEW -l # Lists all user-access files with details like word count, character count, last access, owner, etc.
    VIEW -al # Lists all system files with details
    ```

*   **Read a File:**

    ```
    READ <filename> # Prints the content of the complete file
    ```

*   **Create a File:**

    ```
    CREATE <filename> # Creates an empty file with name <filename>
    ```

*   **Write to a File:**

    ```
    WRITE <filename> <sentence_number>  # Locks the sentence for other users (if no file write access, should return appropriate error)
    <word_index> <content> # Updates the sentence at <word_index> with <content>
    .
    .
    .
    <word_index> <content> # User can update the sentence multiple times
    ETIRW # Relieves the sentence lock, allowing other users to finally write
    ```

    *   After each `WRITE` completion, the sentence index updates.
    *   The content may contain sentence delimiters (., !, ?).
    *   Every period (.), exclamation mark (!), or question mark (?) is a sentence delimiter, even if it is in the middle of a word like “e.g.” or “Umm… ackchually!”.
    *   Consider using a temporary swap file or locks/semaphores for concurrent read-write issues.

*   **Undo Change:**

    ```
    UNDO <filename> # Reverts the last change made to the file
    ```

    Undo is file-specific, not user-specific. If user A makes a change, and user B wants to undo it, user B can also do it. The undo history is maintained by the storage server.

*   **Get Additional Information:**

    ```
    INFO <filename> # Display details like file size, access rights, timestamps, etc.
    ```

*   **Delete a File:**

    ```
    DELETE <filename> # Deletes the file <filename>
    ```

    All data like user access should be accordingly updated to reflect this change.

*   **Stream Content:**

    ```
    STREAM <filename> # Streams the content of the file word by word with a delay of 0.1 seconds
    ```

    Display an error message if the storage server goes down mid-streaming.

*   **List Users:**

    ```
    LIST # Lists all users in the system
    ```

*   **Access:**

    ```
    ADDACCESS -R <filename> <username>  # Adds read access to the user
    ADDACCESS -W <filename> <username>  # Adds write (and read) access to the user
    REMACCESS <filename> <username>  # Removes all access
    ```

    The owner always has both read and write access.

*   **Executable File:**

    ```
    EXEC <filename> # Executes the file content as shell commands
    ```

    Execution happens on the name server; the output is piped to the client.

### System Requirements

*   **Data Persistence:** All files and metadata must be stored persistently.
*   **Access Control:** Enforce access control policies.
*   **Logging:** NM and SS record every request, acknowledgment, and response. NM should display relevant messages in the terminal. Include timestamps, IP, port, usernames, and operation details.
*   **Error Handling:** Provide clear error messages and universal error codes for failures (unauthorized access, file not found, resource contention, system failures).
*   **Efficient Search:** The Name Server should implement efficient search algorithms (faster than O(N) time complexity), potentially using Tries, Hashmaps, etc. Caching should be implemented for recent searches.

### Specifications

1.  **Initialisation**

    *   **Name Server (NM):** Initialize the Naming Server. The IP address and port are publicly known.
    *   **Storage Server (SS):** Upon initialization, the SS sends its IP address, NM connection port, client connection port, and a list of files to the Naming Server.
    *   **Client:** On initialisation, clients ask the user for their username (for file accesses) and pass this information along with its IP, NM port and SS port to the Name Server.

2.  **Name Server**

    *   **Storing Storage Server data:** NM stores information provided by Storage Servers for efficient data request routing.
    *   **Client task feedback:** NM provides timely feedback to clients.

3.  **Storage Servers**

    *   **Adding new storage servers:** New Storage Servers can dynamically add their entries to the NM. The initialisation process at the storage server side follows the same protocol as described in Specification 1.
    *   **Commands Issued by NM:** The Name Server can issue commands to the Storage Servers for creating, editing or deleting files.
    *   **Client Interactions:** Some operations require the client to establish direct connection with the storage server.

4.  **Client**

    Whenever a client boots up, it asks the user for their username. This username is then used for all file access control operations. The system should ensure that users can only perform actions on files they have permissions for, based on their username. This username is relayed to the NM, which stores it along with the client information until the client disconnects.

    Clients initiate communication with the NM to interact with the system.
    *   Any file access request from the client is first sent to the NM, which locates the corresponding Storage Server hosting that file (one of many), using its locally stored information.
    *   Depending on the type of operation requested by the client, the NM may either handle the request as a middleman or facilitate direct communication between the client and the appropriate Storage Server. The operations can be broadly categorized as follows:
        *   Reading, Writing, Streaming : The NM identifies the correct Storage Server and returns the precise IP address and client port for that SS to the client. Subsequently, the client directly communicates with the designated SS. This direct communication is established, and the client continuously receives information packets from the SS until a predefined “STOP” packet is sent or a specified condition for task completion is met. The “STOP” packet serves as a signal to conclude the operation.
        *   Listing files, Basic Info and Access Control : The NM handles these requests directly. It processes the client’s request and retrieves the necessary information from its local storage. Once the information is gathered, the NM sends it back to the client, providing the requested details without involving any Storage Server.
        *   Creating and Deleting Files : The NM determines the appropriate SS and forwards the request to the appropriate SS for execution. The SS processes the request and performs the specified action, such as creating / deleting the file. After successful execution, the SS sends an acknowledgment (ACK) to the NM to confirm task completion. The NM, in turn, conveys this information back to the client, providing feedback on the task’s status.
        *   Execute : The NM requests for information from SS, but the main processing and communication is handled by the NM directly. The NM executes the commands contained within the file and captures the output. This output is then relayed back to the client, providing them with the results of the executed commands.

### Error Codes

Create an `Error_codes.md` file that gives all the error codes and messages defined in the code, also include when a specific code occurs and give reason behind it.